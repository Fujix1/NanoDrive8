#include "png_renderer.h"

#include <FS.h>
#include <PNGdec.h>
#include <SD.h>

#include <new>

#include "disp.h"
#include "esp_heap_caps.h"

static PNG* png = nullptr;
static void* pngMem = nullptr;
static File pngFile;
static String lastPNGPath = "";
static String pngErrorMessage = "";

static constexpr int kPngLargeSourceWidth = 340;   // 小さいスプライトに再配置する最小幅
static constexpr int kPngLargeSourceHeight = 508;  // 最小高
static constexpr size_t kPngFullSpriteSafeBytes = 192 * 1024;
static constexpr int kPngWorkMaxWidth = ((LCD_W + 1) * 3) / 2;
static constexpr int kPngWorkMaxHeight = (127 * 3) / 2;

struct PngRenderLayout {
  float zoomX;
  float zoomY;
  u16_t background;
};

struct PngDecodeTarget {
  bool scaled = false;
  int srcW = 0;
  int srcH = 0;
  int dstW = 0;
  int dstH = 0;
};

static PngDecodeTarget pngDecodeTarget;
static LGFX_Sprite* sprPng = nullptr;
static LGFX_Sprite* sprPngResized = nullptr;
alignas(LGFX_Sprite) static uint8_t sprPngStorage[sizeof(LGFX_Sprite)];
alignas(LGFX_Sprite) static uint8_t sprPngResizedStorage[sizeof(LGFX_Sprite)];

static int roundToInt(float value) {
  return (value >= 0.0f) ? (int)(value + 0.5f) : (int)(value - 0.5f);
}

static int clampInt(int value, int minValue, int maxValue) {
  if (value < minValue) return minValue;
  if (value > maxValue) return maxValue;
  return value;
}

static PngRenderLayout getPNGRenderLayout(int width, int height) {
  if (width == 640 && height == 400) {  // 640x400 の場合比率保持
    return {(float)(LCD_W + 1) / width, 0.2646f, TFT_BLACK};
  } else if (width == 512 && height == 256) {  // 実機解像度の場合比率保持
    const float zoom = (float)(LCD_W + 1) / width;
    return {zoom, zoom, TFT_BLACK};
  }

  if (width >= height) {
    return {(float)(LCD_W + 1) / width, 127.0f / height, C_DARK};
  }
  return {94.5f / width, 127.0f / height, C_DARK};
}

static bool shouldCapPNGSprite(int width, int height) {
  const size_t spriteBytes = (size_t)width * height * 2;
  return width >= kPngLargeSourceWidth || height >= kPngLargeSourceHeight ||
         spriteBytes > kPngFullSpriteSafeBytes;
}

static void getPNGDecodeSize(int srcW, int srcH, const PngRenderLayout& layout, int oversample,
                             int* dstW, int* dstH) {
  const int finalW = clampInt(roundToInt(srcW * layout.zoomX), 1, kPngWorkMaxWidth);
  const int finalH = clampInt(roundToInt(srcH * layout.zoomY), 1, kPngWorkMaxHeight);
  *dstW = clampInt(finalW * oversample, 1, kPngWorkMaxWidth);
  *dstH = clampInt(finalH * oversample, 1, kPngWorkMaxHeight);
  if (*dstW > srcW) *dstW = srcW;
  if (*dstH > srcH) *dstH = srcH;
}

static void beginScaledPNGDecode(int srcW, int srcH, int dstW, int dstH) {
  pngDecodeTarget.scaled = true;
  pngDecodeTarget.srcW = srcW;
  pngDecodeTarget.srcH = srcH;
  pngDecodeTarget.dstW = dstW;
  pngDecodeTarget.dstH = dstH;
}

static void endScaledPNGDecode() {
  pngDecodeTarget = PngDecodeTarget();
}

static void setPNGError(String message) {
  pngErrorMessage = message;
}

static void* myOpen(const char* filename, int32_t* size) {
  pngFile = SD.open(filename);
  *size = pngFile.size();
  return &pngFile;
}

static void myClose(void* handle) {
  if (pngFile) pngFile.close();
}

static int32_t myRead(PNGFILE* handle, u8_t* buffer, int32_t length) {
  if (!pngFile) return 0;
  return pngFile.read(buffer, length);
}

static int32_t mySeek(PNGFILE* handle, int32_t position) {
  if (!pngFile) return 0;
  return pngFile.seek(position);
}

static void pngDraw(PNGDRAW* pDraw) {
  if (png == nullptr || sprPng == nullptr) return;
  u16_t lineBuffer[MAX_PNG_WIDTH];  // Line buffer for rendering
  png->getLineAsRGB565(pDraw, lineBuffer, PNG_RGB565_BIG_ENDIAN, 0xffffffff);

  if (!pngDecodeTarget.scaled) {
    sprPng->pushImage(0, pDraw->y, pDraw->iWidth, 1, lineBuffer);
    return;
  }

  u16_t scaledLineBuffer[kPngWorkMaxWidth];
  int dstTop = (pDraw->y * pngDecodeTarget.dstH) / pngDecodeTarget.srcH;
  int dstBottom =
      ((pDraw->y + 1) * pngDecodeTarget.dstH + pngDecodeTarget.srcH - 1) / pngDecodeTarget.srcH;
  if (dstTop < 0) dstTop = 0;
  if (dstBottom > pngDecodeTarget.dstH) dstBottom = pngDecodeTarget.dstH;
  if (dstTop >= dstBottom) return;

  for (int x = 0; x < pngDecodeTarget.dstW; x++) {
    int srcX = (x * pngDecodeTarget.srcW) / pngDecodeTarget.dstW;
    if (srcX >= pDraw->iWidth) srcX = pDraw->iWidth - 1;
    scaledLineBuffer[x] = lineBuffer[srcX];
  }
  for (int y = dstTop; y < dstBottom; y++) {
    sprPng->pushImage(0, y, pngDecodeTarget.dstW, 1, scaledLineBuffer);
  }
}

bool initPNGRenderer() {
  if (sprPng == nullptr) {
    sprPng = new (sprPngStorage) LGFX_Sprite(&lcd);
  }
  if (sprPngResized == nullptr) {
    sprPngResized = new (sprPngResizedStorage) LGFX_Sprite(&lcd);
  }

  if (png == nullptr) {
    pngMem = heap_caps_malloc(sizeof(PNG), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pngMem == nullptr) {
      Serial.println("ERROR: Failed to allocate PNG object in PSRAM.");
      return false;
    }
    png = new (pngMem) PNG();
  }

  if (sprPngResized->width() == 0 || sprPngResized->height() == 0) {
    sprPngResized->setPsram(true);
    if (sprPngResized->createSprite(LCD_W + 1, 125) == nullptr) {
      Serial.println("ERROR: Failed to allocate PNG resized sprite.");
      return false;
    }
  }
  return true;
}

bool loadPNG(String path, bool AA) {
  pngErrorMessage = "";
  if (png == nullptr || sprPng == nullptr || sprPngResized == nullptr) {
    setPNGError("PNG renderer is not initialized.");
    return false;
  }
  if (path == "") {
    return false;
  }

  if (lastPNGPath == path) {
    return true;
  }
  if (!SD.exists(path)) {
    return false;
  }

  int16_t rc = png->open(path.c_str(), myOpen, myClose, myRead, mySeek, pngDraw);
  if (rc != PNG_SUCCESS) {
    setPNGError(String("PNG file error:\n") + path);
    sprPng->deleteSprite();
    lastPNGPath = "";
    png->close();
    return false;
  }

  const int pngWidth = png->getWidth();
  const int pngHeight = png->getHeight();
  const PngRenderLayout layout = getPNGRenderLayout(pngWidth, pngHeight);

  if (pngWidth > MAX_PNG_WIDTH) {
    setPNGError(String("PNG width is too large.\nMax width is ") + String(MAX_PNG_WIDTH) +
                " px\nFound " + String(pngWidth) + " px\n" + path);
    sprPng->deleteSprite();
    lastPNGPath = "";
    png->close();
    return false;
  }

  sprPng->setPsram(true);
  sprPng->deleteSprite();
  bool useCappedSprite = shouldCapPNGSprite(pngWidth, pngHeight);
  int decodeWidth = pngWidth;
  int decodeHeight = pngHeight;
  if (useCappedSprite) {
    getPNGDecodeSize(pngWidth, pngHeight, layout, 2, &decodeWidth, &decodeHeight);
  }

  void* spriteBuffer = sprPng->createSprite(decodeWidth, decodeHeight);
  if (spriteBuffer == nullptr && !useCappedSprite) {
    useCappedSprite = true;
    getPNGDecodeSize(pngWidth, pngHeight, layout, 2, &decodeWidth, &decodeHeight);
    spriteBuffer = sprPng->createSprite(decodeWidth, decodeHeight);
  }
  if (spriteBuffer == nullptr) {
    getPNGDecodeSize(pngWidth, pngHeight, layout, 1, &decodeWidth, &decodeHeight);
    spriteBuffer = sprPng->createSprite(decodeWidth, decodeHeight);
  }
  if (spriteBuffer == nullptr) {
    constexpr uint32_t psramCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    constexpr uint32_t ramCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    Serial.printf("PNG sprite %dx%d alloc failed: PSRAM free=%u largest=%u, RAM free=%u largest=%u\n",
                  decodeWidth, decodeHeight, (unsigned)heap_caps_get_free_size(psramCaps),
                  (unsigned)heap_caps_get_largest_free_block(psramCaps),
                  (unsigned)heap_caps_get_free_size(ramCaps),
                  (unsigned)heap_caps_get_largest_free_block(ramCaps));
    setPNGError(String("PNG sprite alloc error:\n") + String(decodeWidth) + "x" +
                String(decodeHeight) + "\n" + path);
    sprPng->deleteSprite();
    lastPNGPath = "";
    png->close();
    return false;
  }

  sprPng->fillSprite(layout.background);
  if (useCappedSprite) {
    beginScaledPNGDecode(pngWidth, pngHeight, decodeWidth, decodeHeight);
  }
  rc = png->decode(NULL, 0);
  endScaledPNGDecode();
  if (rc != PNG_SUCCESS) {
    setPNGError(String("PNG decode error: ") + String(rc) + "\n" + path);
    sprPng->deleteSprite();
    lastPNGPath = "";
    png->close();
    return false;
  }

  sprPngResized->fillSprite(layout.background);
  const float w = useCappedSprite ? layout.zoomX * pngWidth / decodeWidth : layout.zoomX;
  const float h = useCappedSprite ? layout.zoomY * pngHeight / decodeHeight : layout.zoomY;
  if (AA) {
    sprPng->pushRotateZoomWithAA(sprPngResized, 84.5, 63, 0, w, h);
  } else {
    sprPng->pushRotateZoom(sprPngResized, 84.5, 63, 0, w, h);
  }
  sprPng->deleteSprite();
  lastPNGPath = path;
  png->close();
  return true;
}

LGFX_Sprite& getPNGSprite() {
  return *sprPngResized;
}

const String& getPNGErrorMessage() {
  return pngErrorMessage;
}
