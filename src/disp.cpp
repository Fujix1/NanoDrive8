#include "./disp.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "ndsif.h"
#include "okim6258.h"
#include "otg.h"
#include "midi_devices.h"
#include "pics.h"
#include "png_renderer.h"
#include "serialaudio.h"
#include "zmusic.h"

class ScopedEncoderDisable {
 public:
  ScopedEncoderDisable() : _restore(input.isEncoderEnabled()) {
    input.setEncoderEnabled(false);
  }
  ~ScopedEncoderDisable() {
    if (_restore) {
      input.setEncoderEnabled(true);
    }
  }

 private:
  bool _restore;
};

LGFX::LGFX(void) {
  {                                     // バス制御の設定を行います。
    auto cfg = _bus_instance.config();  // バス設定用の構造体を取得します。

    // SPIバスの設定
    cfg.spi_host = SPI2_HOST;  // 使用するSPIを選択  ESP32-S2,C3 : SPI2_HOST or
                               // SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
    // ※ ESP-IDFバージョンアップに伴い、VSPI_HOST ,
    // HSPI_HOSTの記述は非推奨になるため、エラーが出る場合は代わりにSPI2_HOST ,
    // SPI3_HOSTを使用してください。
    cfg.spi_mode = 3;                   // SPI通信モードを設定 (0 ~ 3)
    cfg.freq_write = 80000000;          // 送信時のSPIクロック (最大80MHz,
                                        // 80MHzを整数で割った値に丸められます)
    cfg.freq_read = 40000000;           // 受信時のSPIクロック
    cfg.spi_3wire = true;               // 受信をMOSIピンで行う場合はtrueを設定
    cfg.use_lock = true;                // トランザクションロックを使用する場合はtrueを設定
    cfg.dma_channel = SPI_DMA_CH_AUTO;  // 使用するDMAチャンネルを設定 (0=DMA不使用 / 1=1ch /
                                        // 2=ch / SPI_DMA_CH_AUTO=自動設定)
    // ※
    // ESP-IDFバージョンアップに伴い、DMAチャンネルはSPI_DMA_CH_AUTO(自動設定)が推奨になりました。1ch,2chの指定は非推奨になります。
    cfg.pin_sclk = LCD_CLK;                  // SPIのSCLKピン番号を設定
    cfg.pin_mosi = LCD_MOSI;                 // SPIのMOSIピン番号を設定
    cfg.pin_miso = -1;                       // SPIのMISOピン番号を設定 (-1 = disable)
    cfg.pin_dc = LCD_DC;                     // SPIのD/Cピン番号を設定  (-1 = disable)
    _bus_instance.config(cfg);               // 設定値をバスに反映します。
    _panel_instance.setBus(&_bus_instance);  // バスをパネルにセットします。
  }

  {                                       // 表示パネル制御の設定を行います。
    auto cfg = _panel_instance.config();  // 表示パネル設定用の構造体を取得します。

    cfg.pin_cs = -1;        // CSが接続されているピン番号   (-1 = disable)
    cfg.pin_rst = LCD_RST;  // LCD_RST;  // RSTが接続されているピン番号  (-1 = disable)
    cfg.pin_busy = -1;      // BUSYが接続されているピン番号 (-1 = disable)

    cfg.panel_width = 170;     // 実際に表示可能な幅
    cfg.panel_height = 320;    // 実際に表示可能な高さ
    cfg.offset_x = 35;         // パネルのX方向オフセット量
    cfg.offset_y = 0;          // パネルのY方向オフセット量
    cfg.offset_rotation = 2;   // 回転方向の値のオフセット 0~7 (4~7は上下反転)
    cfg.dummy_read_pixel = 8;  // ピクセル読出し前のダミーリードのビット数
    cfg.dummy_read_bits = 1;   // ピクセル以外のデータ読出し前のダミーリードのビット数
    cfg.readable = true;       // データ読出しが可能な場合 trueに設定
    cfg.invert = true;         // パネルの明暗が反転してしまう場合 trueに設定
    cfg.rgb_order = false;     // パネルの赤と青が入れ替わってしまう場合 trueに設定
    cfg.dlen_16bit = false;    // 16bitパラレルやSPIでデータ長を16bit単位で送信するパネルの場合
                               // trueに設定
    cfg.bus_shared = false;    // SDカードとバスを共有している場合
                               // trueに設定(drawJpgFile等でバス制御を行います)

    _panel_instance.config(cfg);
  }
  setPanel(&_panel_instance);  // 使用するパネルをセットします。
}

LGFX lcd;

static LGFX_Sprite frameBuffer(&lcd);
static LGFX_Sprite keyboardBuffer(&lcd);     // キーボード用
static LGFX_Sprite keyboardBufferSub(&lcd);  // キーボード用
static LGFX_Sprite panMarkerCenter(&lcd);
static LGFX_Sprite panMarkerLeft(&lcd);
static LGFX_Sprite panMarkerRight(&lcd);
static LGFX_Sprite panMarkerMute(&lcd);

static bool kVisualRotate180 = false;
// Protected by spFrameBuffer; invalidate on every full Visual redraw.
static bool keyboardSnapshotValid[DEVICE_COUNT] = {};
static NoteInfo drawnKeyboardNotes[DEVICE_COUNT][MAX_CHANNELS] = {};
static u8_t drawnKeyboardMask = 0;
static uint16_t drawnKeyboardColor = 0;

static constexpr unsigned long kFontCacheSize =
    16 * 1024;  // OpenFontRender キャッシュ上限（バイト）

static constexpr u8_t kLevelSpriteCount = 16;  // level 0 .. 15
static constexpr u16_t kLevelSpriteWidth = levelsWidth;
static constexpr u16_t kLevelSpriteHeight = 17;
static constexpr u8_t kNumberSpriteCount = 11;  // "--", 9 .. 0
static constexpr u16_t kNumberSpriteWidth = numbersWidth;
static constexpr u16_t kNumberSpriteHeight = 8;

// 負の秒数を -M:SS として表示できるようにする。
static void formatTimestamp(char* buffer, size_t size, int64_t sec) {
  const bool isNegative = sec < 0;
  const uint64_t absSec =
      isNegative ? static_cast<uint64_t>(-(sec + 1)) + 1 : static_cast<uint64_t>(sec);
  snprintf(buffer, size, "%s%llu:%02u", isNegative ? "-" : "",
           static_cast<unsigned long long>(absSec / 60), static_cast<unsigned int>(absSec % 60));
}
// 回転前の液晶座標では、横向き表示の左方向が Y の増加方向になる。
static constexpr int kVisualHeaderFontSize = 14;
static constexpr int kVisualTimestampWidth = 36;
static constexpr int kVisualVolumeWidth = 37;
static constexpr int kVisualVolumeY = kVisualTimestampWidth - 1;
static constexpr int kVisualTempoY = 74;
static constexpr int kVisualTempoWidth = 36;
static constexpr int kVisualShuffleY = 110;
static constexpr int kVisualShuffleIconSize = 18;

// 時刻文字列の最大桁数にも収まる幅を取り、3 項目で使い回す。
static constexpr int kVisualHeaderWorkWidth = 24 * kVisualHeaderFontSize;
static LGFX_Sprite visualHeaderWork(&lcd);

// 画像の上からの順序。横向きに表示すると VGM が左端になる。
enum VisualLabel : u8_t { kLabelPcm8, kLabelZms, kLabelMdx, kLabelVgm, kLabelSpriteCount };
static constexpr u16_t kLabelSpriteWidth = labelsWidth;
static constexpr u16_t kLabelSpriteHeight = labelsHeight / kLabelSpriteCount;
static constexpr u16_t kLabelX = 155;
static constexpr u16_t kLabelStartY = 132;  // 消灯ラベルの背景画像に合わせる。
static constexpr u16_t kLabelGap = 2;
static_assert(labelsHeight % kLabelSpriteCount == 0, "Visual label sheet has incomplete tiles");
static constexpr u16_t kLevelWaterfallAccelQ8 = 16;         // 落下加速度
static constexpr u16_t kLevelWaterfallInitialSpeedQ8 = 32;  // 落下開始初速
static constexpr u8_t kPeakHoldDelayFrames = 10;            // ピークホールドフレーム数
static constexpr u8_t kPeakLineX0 = 29;
static constexpr u8_t kPeakLineYTop = 2;
static constexpr u8_t kPeakLineYBottom = 14;
static constexpr u16_t kNoteDrawX = 115;        // キー表示 X
static constexpr u16_t kNoteDrawBottomY = 263;  // キー表示 Y 下端
static u16_t levelSprite[kLevelSpriteCount]
                        [kLevelSpriteWidth * kLevelSpriteHeight];      // レベルメータの各スプライト
static u16_t levelWorkBuffer[kLevelSpriteWidth * kLevelSpriteHeight];  // レベルメータ作業用バッファ
static u16_t numberSprite[kNumberSpriteCount]
                         [kNumberSpriteWidth * kNumberSpriteHeight];  // 数字表示の各スプライト
static u16_t numberWorkBuffer[kNumberSpriteWidth * (kNumberSpriteHeight * 2)];  // 2文字表示作業用
static u16_t labelSprite[kLabelSpriteCount]
                        [kLabelSpriteWidth * kLabelSpriteHeight];  // ラベル表示の各スプライト
static u16_t visualRowBuffer[LCD_W];                               // 低頻度画像の180度反転用
static constexpr int kLevelDrawX = 67;                             // レベルメータX
static constexpr int kLevelDrawBottomY = 262;                      // レベルメータY下端
static int8_t lastTrackPan[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
static int8_t lastTrackLevel[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
static int8_t lastTrackPeak[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
static int16_t lastTrackNote[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
static u8_t heldTrackNote[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static u16_t trackLevelDisplayQ8[16] = {0};
static u16_t trackLevelFallSpeedQ8[16] = {0};
static u16_t trackPeakDisplayQ8[16] = {0};
static u16_t trackPeakFallSpeedQ8[16] = {0};
static u8_t trackPeakHoldFrames[16] = {0};
static u8_t keyboardDrawChannelMask = 0;

static int visualX(int x, int w) {
  return kVisualRotate180 ? LCD_W - x - w : x;
}

static int visualY(int y, int h) {
  return kVisualRotate180 ? LCD_H - y - h : y;
}

static void copyVisualImage(u16_t* dst, const u16_t* src, int w, int h) {
  if (!kVisualRotate180) {
    memcpy(dst, src, sizeof(u16_t) * w * h);
    return;
  }

  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      dst[y * w + x] = src[(h - 1 - y) * w + (w - 1 - x)];
    }
  }
}

static void pushVisualImage(LGFX_Sprite& target, int x, int y, int w, int h, const u16_t* src) {
  if (!kVisualRotate180) {
    target.pushImage(x, y, w, h, src);
    return;
  }

  const int dstX = visualX(x, w);
  const int dstY = visualY(y, h);
  for (int row = 0; row < h; row++) {
    for (int col = 0; col < w; col++) {
      visualRowBuffer[col] = src[(h - 1 - row) * w + (w - 1 - col)];
    }
    target.pushImage(dstX, dstY + row, w, 1, visualRowBuffer);
  }
}

static void pushPreparedVisualImage(LGFX_Sprite& target, int x, int y, int w, int h,
                                    const u16_t* src) {
  if (!kVisualRotate180) {
    target.pushImage(x, y, w, h, src);
    return;
  }

  for (int row = 0; row < h; row++) {
    for (int col = 0; col < w; col++) {
      visualRowBuffer[col] = src[(h - 1 - row) * w + (w - 1 - col)];
    }
    target.pushImage(x, y + row, w, 1, visualRowBuffer);
  }
}

static void pushVisualSpriteToFrameBuffer(LGFX_Sprite& sprite, int x, int y) {
  sprite.pushSprite(&frameBuffer, visualX(x, sprite.width()), visualY(y, sprite.height()));
}

static void pushVisualSpriteToLcd(LGFX_Sprite& sprite, int x, int y) {
  sprite.pushSprite(visualX(x, sprite.width()), visualY(y, sprite.height()));
}

static bool drawVisualHeaderText(LGFX_Sprite& target, int y, bool toFrameBuffer, const char* text,
                                 Align align, const unsigned char* font, size_t fontSize) {
  if (target.width() == 0) return false;
  target.fillSprite(TFT_BLACK);
  if (text[0] != '\0') {
    LGFX_Sprite& source = visualHeaderWork;
    if (source.width() == 0) return false;
    if (disp.render.loadFont(font, fontSize) != 0) return false;
    disp.render.setFontSize(kVisualHeaderFontSize);
    const int width = target.height();
    // 桁数が増えた場合も、隣接する表示領域にかからないよう文字列の幅を収める。
    const int textWidth = static_cast<int>(disp.render.getTextWidth("%s", text));
    const int sourceWidth = std::max(width, textWidth);
    if (sourceWidth > source.width()) {
      disp.render.unloadFont();
      return false;
    }

    source.fillSprite(TFT_BLACK);
    // 有効幅で描画を切り抜き、回転時は残りの黒い部分を透過する。
    source.setClipRect(0, 0, sourceWidth, kVisualHeaderFontSize);
    disp.render.setDrawer(source);
    disp.render.setAlignment(align);
    disp.render.setFontColor(C_MDX_ON, TFT_BLACK);
    const int cursorX = align == Align::TopCenter  ? sourceWidth / 2
                        : align == Align::TopRight ? sourceWidth
                                                   : 0;
    disp.render.setCursor(cursorX, 0);
    disp.render.printf("%s", text);
    source.clearClipRect();
    disp.render.unloadFont();

    source.setPivot(sourceWidth / 2.0f, source.height() / 2.0f);
    const float angle = kVisualRotate180 ? 90.0f : -90.0f;
    const float scale = static_cast<float>(width) / sourceWidth;
    source.pushRotateZoom(&target, target.width() / 2.0f, width / 2.0f, angle, scale, 1.0f,
                          TFT_BLACK);
  }

  const int x = LCD_W - target.width() - 1;
  if (toFrameBuffer) {
    pushVisualSpriteToFrameBuffer(target, x, y);
  } else {
    pushVisualSpriteToLcd(target, x, y);
  }
  return true;
}

static void pushVisualBufferToLcd(int x, int y, int w, int h, const u16_t* data) {
  lcd.pushImage(visualX(x, w), visualY(y, h), w, h, data);
}

static void fillVisualRect(LGFX_Sprite& sprite, int x, int y, int w, int h) {
  if (kVisualRotate180) {
    sprite.fillRect(sprite.width() - x - w, sprite.height() - y - h, w, h);
  } else {
    sprite.fillRect(x, y, w, h);
  }
}

static void createVisualShuffleIconSprite(LGFX_Sprite& target, u16_t color) {
  LGFX_Sprite source(&lcd);
  source.setPsram(false);
  source.createSprite(kVisualShuffleIconSize, kVisualShuffleIconSize);
  if (source.width() == 0) {
    return;
  }

  target.deleteSprite();
  target.setPsram(false);
  target.createSprite(kVisualShuffleIconSize, kVisualShuffleIconSize);
  if (target.width() == 0) {
    source.deleteSprite();
    return;
  }

  source.fillSprite(TFT_BLACK);
  disp.render.setDrawer(source);
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setFontSize(15);
  disp.render.setAlignment(Align::TopCenter);
  disp.render.setFontColor(color, TFT_BLACK);
  disp.render.setCursor(kVisualShuffleIconSize / 2, 1);
  disp.render.printf("丂");
  disp.render.unloadFont();

  target.fillSprite(TFT_BLACK);
  const float center = kVisualShuffleIconSize / 2.0f;
  source.setPivot(center, center);
  const float angle = kVisualRotate180 ? 90.0f : -90.0f;
  source.pushRotateZoom(&target, center, center, angle, 1.0f, 1.0f, TFT_BLACK);
  source.deleteSprite();
}

// パンマーカー切り出し
static void cutPanMarkerSprite(LGFX_Sprite& sprite, int markerIndex) {
  const int markerHeight = panmarkersHeight / 4;
  sprite.setPsram(false);
  sprite.createSprite(panmarkersWidth, markerHeight);

  if (kVisualRotate180) {
    for (int y = 0; y < markerHeight; y++) {
      const int srcY = markerIndex * markerHeight + (markerHeight - 1 - y);
      for (int x = 0; x < panmarkersWidth; x++) {
        visualRowBuffer[x] = panmarkers[srcY * panmarkersWidth + (panmarkersWidth - 1 - x)];
      }
      sprite.pushImage(0, y, panmarkersWidth, 1, visualRowBuffer);
    }
  } else {
    for (int y = 0; y < markerHeight; y++) {
      const int srcY = markerIndex * markerHeight + y;
      const u16_t* src = &panmarkers[srcY * panmarkersWidth];
      sprite.pushImage(0, y, panmarkersWidth, 1, src);
    }
  }
}

// レベルメータ画像切り出し
static void cutLevelSprite(u8_t levelIndex) {
  if (levelIndex >= kLevelSpriteCount) {
    return;
  }

  const u16_t srcY = (u16_t)(levelIndex * kLevelSpriteHeight);
  u16_t* dst = levelSprite[levelIndex];

  if (kVisualRotate180) {
    for (u16_t y = 0; y < kLevelSpriteHeight; y++) {
      for (u16_t x = 0; x < kLevelSpriteWidth; x++) {
        dst[y * kLevelSpriteWidth + x] =
            levels[(srcY + (kLevelSpriteHeight - 1 - y)) * levelsWidth +
                   (kLevelSpriteWidth - 1 - x)];
      }
    }
  } else {
    for (u16_t y = 0; y < kLevelSpriteHeight; y++) {
      const u16_t* src = &levels[(srcY + y) * levelsWidth];
      memcpy(&dst[y * kLevelSpriteWidth], src, sizeof(u16_t) * kLevelSpriteWidth);
    }
  }
}

// 数字画像切り出し
static void cutNumberSprite(u8_t glyphIndex) {
  if (glyphIndex >= kNumberSpriteCount) {
    return;
  }

  const u16_t srcY = (u16_t)(glyphIndex * kNumberSpriteHeight);
  u16_t* dst = numberSprite[glyphIndex];

  if (kVisualRotate180) {
    for (u16_t y = 0; y < kNumberSpriteHeight; y++) {
      for (u16_t x = 0; x < kNumberSpriteWidth; x++) {
        dst[y * kNumberSpriteWidth + x] =
            numbers[(srcY + (kNumberSpriteHeight - 1 - y)) * numbersWidth +
                    (kNumberSpriteWidth - 1 - x)];
      }
    }
  } else {
    for (u16_t y = 0; y < kNumberSpriteHeight; y++) {
      const u16_t* src = &numbers[(srcY + y) * numbersWidth];
      memcpy(&dst[y * kNumberSpriteWidth], src, sizeof(u16_t) * kNumberSpriteWidth);
    }
  }
}

// ラベル画像切り出し
static void cutLabelSprite(u8_t labelIndex) {
  if (labelIndex >= kLabelSpriteCount) {
    return;
  }

  const u16_t* src = &labels[labelIndex * kLabelSpriteWidth * kLabelSpriteHeight];
  copyVisualImage(labelSprite[labelIndex], src, kLabelSpriteWidth, kLabelSpriteHeight);
}

// ラベルの描画
static void drawLabelClip(LGFX_Sprite& target, VisualLabel label) {
  const int y = kLabelStartY + label * (kLabelSpriteHeight + kLabelGap);
  target.pushImage(visualX(kLabelX, kLabelSpriteWidth), visualY(y, kLabelSpriteHeight),
                   kLabelSpriteWidth, kLabelSpriteHeight, labelSprite[label]);
}

static u8_t getNumberGlyphIndex(char c) {
  if (c == '-') {
    return 0;
  }
  if (c >= '0' && c <= '9') {
    return (u8_t)(10 - (c - '0'));
  }
  return 0;
}

static u8_t noteInfoToDisplayNoteNo(t_device device, const NoteInfo& ni) {
  if (ni.octave < 0 || ni.octave > 8 || ni.note < 0 || ni.note > 11) {
    return 0xff;
  }

  int noteNo = -1;
  switch (device) {
    case YM2151:
      noteNo = ni.octave * 12 + ni.note - 3;
      break;
    case OKIM6258_KEY:
      noteNo = ni.octave * 12 + ni.note - 9;
      break;
    default:
      return 0xff;
  }

  if (noteNo < 0 || noteNo > 96) {
    return 0xff;
  }
  return (u8_t)noteNo;
}

static u8_t updateTrackLevelWaterfall(u8_t trackNo, u8_t targetLevel) {
  if (trackNo >= 16) {
    return 0;
  }
  if (targetLevel >= kLevelSpriteCount) {
    targetLevel = kLevelSpriteCount - 1;
  }

  const u16_t targetQ8 = (u16_t)(targetLevel << 8);
  u16_t& displayQ8 = trackLevelDisplayQ8[trackNo];
  u16_t& fallSpeedQ8 = trackLevelFallSpeedQ8[trackNo];

  if (displayQ8 <= targetQ8) {
    displayQ8 = targetQ8;
    fallSpeedQ8 = 0;
  } else {
    if (fallSpeedQ8 == 0) {
      fallSpeedQ8 = kLevelWaterfallInitialSpeedQ8;
    }
    fallSpeedQ8 = (u16_t)(fallSpeedQ8 + kLevelWaterfallAccelQ8);
    if (displayQ8 > fallSpeedQ8) {
      displayQ8 = (u16_t)(displayQ8 - fallSpeedQ8);
    } else {
      displayQ8 = 0;
    }
    if (displayQ8 < targetQ8) {
      displayQ8 = targetQ8;
      fallSpeedQ8 = 0;
    }
  }

  return (u8_t)(displayQ8 >> 8);
}

static u8_t updateTrackPeakHold(u8_t trackNo) {
  if (trackNo >= 16) {
    return 0;
  }

  const u16_t currentQ8 = trackLevelDisplayQ8[trackNo];
  u16_t& peakQ8 = trackPeakDisplayQ8[trackNo];
  u16_t& fallSpeedQ8 = trackPeakFallSpeedQ8[trackNo];
  u8_t& holdFrames = trackPeakHoldFrames[trackNo];

  if (peakQ8 <= currentQ8) {
    peakQ8 = currentQ8;
    fallSpeedQ8 = 0;
    holdFrames = kPeakHoldDelayFrames;
  } else if (holdFrames > 0) {
    holdFrames--;
  } else {
    if (fallSpeedQ8 == 0) {
      fallSpeedQ8 = kLevelWaterfallInitialSpeedQ8;
    }
    fallSpeedQ8 = (u16_t)(fallSpeedQ8 + kLevelWaterfallAccelQ8);
    if (peakQ8 > fallSpeedQ8) {
      peakQ8 = (u16_t)(peakQ8 - fallSpeedQ8);
    } else {
      peakQ8 = 0;
    }
    if (peakQ8 < currentQ8) {
      peakQ8 = currentQ8;
      fallSpeedQ8 = 0;
    }
  }

  return (u8_t)(peakQ8 >> 8);
}

// Caller holds spFrameBuffer. Also clear hidden-window history on protocol RESET.
static void resetVisualHistory() {
  memset(keyboardSnapshotValid, 0, sizeof(keyboardSnapshotValid));
  for (int i = 0; i < 16; i++) {
    lastTrackPan[i] = -1;
    lastTrackLevel[i] = -1;
    lastTrackPeak[i] = -1;
    lastTrackNote[i] = -1;
    heldTrackNote[i] = 0xff;
    trackLevelDisplayQ8[i] = 0;
    trackLevelFallSpeedQ8[i] = 0;
    trackPeakDisplayQ8[i] = 0;
    trackPeakFallSpeedQ8[i] = 0;
    trackPeakHoldFrames[i] = 0;
  }
}

static TimerHandle_t hDispTimer;
static TaskHandle_t hDispUpdateTask;
static SemaphoreHandle_t serialVisualResetDone;
static std::atomic<bool> serialVisualResetPending{false};

void serialModeResetVisual() {
  // The serial receiver is the only caller. Audio has already stopped on RESET.
  configASSERT(hDispUpdateTask != nullptr && serialVisualResetDone != nullptr);
  serialVisualResetPending.store(true, std::memory_order_release);
  xTaskNotifyGive(hDispUpdateTask);
  xSemaphoreTake(serialVisualResetDone, portMAX_DELAY);
}

static Label lblTitle =
    Label(0, 26, LCD_W, C_ACCENT_LIGHT, C_BASEBG, 21, SCROLL_SPEED_TITLE, Align::TopCenter);
static Label lblGame =
    Label(0, 51, LCD_W, C_LIGHTGRAY, C_BASEBG, 16, SCROLL_SPEED_GAME, Align::TopCenter);
static constexpr int kPlayerDetailsY = 204;
static Label lblAuthor =
    Label(28, kPlayerDetailsY + 20, LCD_W - 28, C_GRAY, C_BASEBG, 17, SCROLL_SPEED_AUTHOR,
          Align::TopLeft);
static Label lblSystem =
    Label(28, kPlayerDetailsY, LCD_W - 28, C_GRAY, C_BASEBG, 17, SCROLL_SPEED_AUTHOR, Align::TopLeft);
static Label lblDetail =
    Label(28, kPlayerDetailsY + 41, LCD_W - 28, C_GRAY, C_BASEBG, 17, SCROLL_SPEED_AUTHOR,
          Align::TopLeft);
static RotatedLabel lblSongTitle =
    RotatedLabel(133, 0, 268, TFT_WHITE, C_BASEBG, 17, SCROLL_SPEED_TITLE, Align::TopLeft);

static void preparePlayerLabels(const tDispData& data) {
  if (ndConfig.get(CFG_LANG) == LANG_JA) {
    lblTitle.prepareCaption(data.trackJp);
    lblGame.prepareCaption(data.gameJp);
    lblAuthor.prepareCaption(data.authorJp);
    lblSystem.prepareCaption(data.systemJp);
  } else {
    lblTitle.prepareCaption(data.trackEn);
    lblGame.prepareCaption(data.gameEn);
    lblAuthor.prepareCaption(data.authorEn);
    lblSystem.prepareCaption(data.systemEn);
  }
  if (data.usesBothPorts) {
    lblDetail.prepareCaption(ndConfig.get(CFG_LANG) == LANG_JA ? "マルチティンバー" : "Multitimbral");
  } else {
    lblDetail.prepareCaption(data.date);
  }
}

static void drawPreparedPlayerLabels() {
  lblTitle.drawPrepared();
  lblGame.drawPrepared();
  lblAuthor.drawPrepared();
  lblSystem.drawPrepared();
  lblDetail.drawPrepared();
}

static String getVisualSongTitle(const tDispData& data) {
  const bool isJapanese = ndConfig.get(CFG_LANG) == LANG_JA;
  if (ND::currentMode == MODE_SERIAL) {
    const char* title = isJapanese ? "シリアルモード / NDSIF v" : "Serial Mode / NDSIF v";
    return String(title) + ndsif::VERSION;
  }
  String songTitle;
  if (isJapanese) {
    songTitle = data.trackJp;
    if ((ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ) &&
        data.gameJp != "") {
      songTitle += " / " + data.gameJp;
    }
  } else {
    songTitle = data.trackEn;
    if ((ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ) &&
        data.gameEn != "") {
      songTitle += " / " + data.gameEn;
    }
  }
  return songTitle;
}

static void prepareVisualSongTitle(const tDispData& data) {
  lblSongTitle.prepareCaption(getVisualSongTitle(data));
}

static SemaphoreHandle_t spFrameBuffer;  // 描画用セマフォ

//---------------------------------------------------------------------------
// 長い文字を ... 省略する文字描画
void printWithEllipsis(OpenFontRender& render, const char* text, int x, int y, int maxWidth,
                       int dotsWidth) {
  if (!text || maxWidth <= 0) return;

  static constexpr char dots[] = "...";
  if (dotsWidth < 0) dotsWidth = render.getTextWidth(dots);

  if (dotsWidth > maxWidth) return;

  u16_t fitLen = render.getUtf8BytesForWidth(text, maxWidth, dotsWidth);
  if (text[fitLen] == '\0') {
    render.drawString(text, x, y, render.getFontColor(), render.getBackgroundColor(),
                      render.getLayout());
    return;
  }

  if (fitLen == 0) {
    render.drawString(dots, x, y, render.getFontColor(), render.getBackgroundColor(),
                      render.getLayout());
    return;
  }

  char buf[256];
  if (fitLen > sizeof(buf) - 4) fitLen = sizeof(buf) - 4;
  memcpy(buf, text, fitLen);
  memcpy(buf + fitLen, dots, 4);
  render.drawString(buf, x, y, render.getFontColor(), render.getBackgroundColor(),
                    render.getLayout());
}

//---------------------------------------------------------------------------
// Panel class

// スクロールバー描画
void Panel::drawScrollbar() {
  // スクロールバー背景描画
  _spriteScrollBarBG.pushSprite(&_spriteScrollBar, 0, 0);
  if (_innerHeight > height) {
    const int32_t proportionalHeight = _maxBarHeight * height / _innerHeight;
    const int32_t barHeight = proportionalHeight > 0 ? proportionalHeight : 1;
    const int32_t barTop =
        static_cast<int64_t>(_maxBarHeight - barHeight) * scrollTop / (_innerHeight - height);
    const int32_t radius = _borderRadius < barHeight / 2 ? _borderRadius : barHeight / 2;
    _spriteScrollBar.fillRoundRect(PADDING, INDICATORHEIGHT + barTop, SCROLLBARWIDTH - PADDING * 2,
                                   barHeight, radius, C_MID);
  }
}

void Panel::redrawItem(LGFX_Sprite& targetBuffer, int index) {
  if (!_renderer || index < 0 || index >= _itemCount) return;

  int firstIndex = scrollTop / _itemHeight;
  int lastIndex = (scrollTop + height - 1) / _itemHeight;

  if (firstIndex < 0) firstIndex = 0;
  if (lastIndex >= _itemCount) lastIndex = _itemCount - 1;
  if (index < firstIndex || index > lastIndex) return;

  int drawY = y + index * _itemHeight - scrollTop;
  bool selected = (index == currentIndex);
  _renderer->onDrawItem(targetBuffer, index, x, drawY, width - SCROLLBARWIDTH, selected);
}

void Panel::redrawScrollEdgeItems(LGFX_Sprite& targetBuffer, int scrollDelta) {
  if (scrollDelta == 0 || _itemCount <= 0) return;

  int firstIndex = scrollTop / _itemHeight;
  int lastIndex = (scrollTop + height - 1) / _itemHeight;
  int redrawCount = (abs(scrollDelta) + _itemHeight - 1) / _itemHeight + 1;

  if (firstIndex < 0) firstIndex = 0;
  if (lastIndex >= _itemCount) lastIndex = _itemCount - 1;

  if (scrollDelta > 0) {
    for (int i = 0; i < redrawCount; i++) {
      redrawItem(targetBuffer, lastIndex - i);
    }
    return;
  }

  for (int i = 0; i < redrawCount; i++) {
    redrawItem(targetBuffer, firstIndex + i);
  }
}

void Panel::redrawVisibleItems(LGFX_Sprite& targetBuffer) {
  if (!_renderer) return;

  int firstIndex = scrollTop / _itemHeight;
  int lastIndex = (scrollTop + height - 1) / _itemHeight;

  if (firstIndex < 0) firstIndex = 0;
  if (lastIndex >= _itemCount) lastIndex = _itemCount - 1;

  for (int index = firstIndex; index <= lastIndex; index++) {
    int drawY = y + index * _itemHeight - scrollTop;
    bool selected = (index == currentIndex);
    _renderer->onDrawItem(targetBuffer, index, x, drawY, width - SCROLLBARWIDTH, selected);
  }
}

// フレームバッファに内容を描画
void Panel::update(LGFX_Sprite& targetBuffer) {
  int scrollDelta = scrollTop - _prevScrollTop;
  bool reuseScrolledContent = !_needsFullRedraw && _itemCount == _prevItemCount &&
                              scrollDelta != 0 && abs(scrollDelta) < height;
  bool fullRedraw = _needsFullRedraw || _itemCount != _prevItemCount ||
                    (scrollTop != _prevScrollTop && !reuseScrolledContent);
  int itemWidth = width - SCROLLBARWIDTH;

  targetBuffer.setClipRect(x, y, itemWidth, height);

  if (fullRedraw) {
    targetBuffer.fillRect(x, y, itemWidth, height, TFT_WHITE);
  }

  if (_renderer) {
    if (fullRedraw) {
      redrawVisibleItems(targetBuffer);
    } else if (reuseScrolledContent) {
      if (scrollDelta > 0) {
        targetBuffer.copyRect(x, y, itemWidth, height - scrollDelta, x, y + scrollDelta);
        targetBuffer.fillRect(x, y + height - scrollDelta, itemWidth, scrollDelta, TFT_WHITE);
      } else {
        int shift = -scrollDelta;
        targetBuffer.copyRect(x, y + shift, itemWidth, height - shift, x, y);
        targetBuffer.fillRect(x, y, itemWidth, shift, TFT_WHITE);
      }

      redrawScrollEdgeItems(targetBuffer, scrollDelta);
      if (_prevCurrentIndex != currentIndex) {
        redrawItem(targetBuffer, _prevCurrentIndex);
        redrawItem(targetBuffer, currentIndex);
      }
    } else if (currentIndex != _prevCurrentIndex) {
      redrawItem(targetBuffer, _prevCurrentIndex);
      redrawItem(targetBuffer, currentIndex);
    }
  }

  targetBuffer.clearClipRect();

  // スクロールバーをバッファに描画
  drawScrollbar();

  // スクロールバースプライト転送
  _spriteScrollBar.pushSprite(&targetBuffer, x + width - SCROLLBARWIDTH, y);

  _prevCurrentIndex = currentIndex;
  _prevScrollTop = scrollTop;
  _prevItemCount = _itemCount;
  _needsFullRedraw = false;
}

// アイテムカウントを更新
void Panel::setItemCount(int newItemCount) {
  if (_itemCount != newItemCount) {
    _needsFullRedraw = true;
  }
  _itemCount = newItemCount;
  _innerHeight = _itemCount * _itemHeight;
}

void Panel::invalidate() {
  _needsFullRedraw = true;
}

void Panel::resetScroll() {
  scrollTop = 0;
  _prevScrollTop = 0;
  _needsFullRedraw = true;
}

// アイテムを見える場所に持ってくる
void Panel::ensureVisible() {
  int itemTop = currentIndex * _itemHeight;
  int itemBottom = itemTop + _itemHeight;

  if (itemTop < scrollTop) {
    scrollTop = itemTop;
  } else if (itemBottom > scrollTop + height) {
    scrollTop = itemBottom - height;
  }

  int maxScroll = _innerHeight - height;
  if (maxScroll < 0) maxScroll = 0;
  if (scrollTop < 0) scrollTop = 0;
  if (scrollTop > maxScroll) scrollTop = maxScroll;

  drawScrollbar();
}

// クリック処理呼び出し
void Panel::clickCurrentItem() {
  if (_renderer == nullptr) return;
  _renderer->onClick(currentIndex);
}

//---------------------------------------------------------------------------
// Scrolling label class
Label::Label(const int16_t x, const int16_t y, const int16_t w, const u16_t fontColor,
             const u16_t bgColor, const u16_t fontSize, const float scrollSpeed,
             const Align textAlign) {
  _x = x;
  _y = y;
  _labelWidth = w;
  _fontColor = fontColor;
  _bgColor = bgColor;
  _fontSize = fontSize;
  _scrollSpeed = scrollSpeed;
  _textAlign = textAlign;
}

void Label::prepareCaption(const String& newCaption) {
  if (_caption != newCaption || _sprite.width() == 0) {
    _enabled = false;
    _caption = newCaption;
    _sprite.deleteSprite();

    OpenFontRender ofr;

    ofr.setUseRenderTask(false);

    ofr.setDrawer(_sprite);
    if (ofr.loadFont(fontMain, sizeof(fontMain)) != 0) return;

    ofr.setFontSize(_fontSize);
    ofr.setFontColor(_fontColor, _bgColor);
    _textWidth = ofr.getTextWidth(_caption.c_str());
    _devWidth = ofr.getTextWidth(TITLE_DEVIDER) + ofr.getTextWidth("/");
    _sprite.setPsram(true);

    String renderCaption = _caption;
    _isScrolling = _textWidth > _labelWidth &&
                   _sprite.createSprite(_textWidth + _devWidth, _fontSize) != nullptr;
    if (_isScrolling) {
      renderCaption += TITLE_DEVIDER;

      ofr.setAlignment(Align::TopLeft);
      ofr.setCursor(0, 0);
    } else {
      if (_sprite.createSprite(_labelWidth, _fontSize) == nullptr) return;
      const Align align = _textWidth > _labelWidth ? Align::TopLeft : _textAlign;
      ofr.setAlignment(align);
      if (align == Align::TopCenter) {
        ofr.setCursor(_labelWidth / 2, 0);
      } else {
        ofr.setCursor(0, 0);
      }
    }

    _sprite.fillSprite(_bgColor);
    ofr.drawString(renderCaption.c_str(), ofr.getCursorX(), ofr.getCursorY(), _fontColor, _bgColor);
    ofr.unloadFont();
  }
}

void Label::drawPrepared() {
  if (_sprite.width() == 0) return;
  _sprite.pushSprite(&frameBuffer, _x, _y);
  _n = 0;
  _lastDrawOffset = -1;
  _scrollCount = 0;
  _startTick = millis();
  _enabled = true;
}

void Label::setCaption(const String& newCaption) {
  prepareCaption(newCaption);
  drawPrepared();
}

void Label::update() {
  if (!_enabled || !_isScrolling) return;

  // スクロール回数チェック
  const int32_t scrollLimit = ndConfig.get(CFG_SCROLL);
  if (scrollLimit != SCROLL_INFINITE && _scrollCount >= scrollLimit) return;

  u32_t now = millis();
  if (now - _startTick < SCROLL_DELAY) return;

  const int32_t loopWidth = _textWidth + _devWidth;
  const int32_t drawOffset = (int32_t)_n;
  if (drawOffset != _lastDrawOffset) {
    lcd.setClipRect(_x, _y, _labelWidth, _sprite.height());
    _sprite.pushSprite(&lcd, _x - drawOffset, _y);

    // 先頭側が見えるラップ境界のときだけ2枚目を描画する
    if (drawOffset + (int32_t)_labelWidth > loopWidth) {
      _sprite.pushSprite(&lcd, _x + loopWidth - drawOffset, _y);
    }
    _lastDrawOffset = drawOffset;
  }

  if (_n < loopWidth - _scrollSpeed) {
    _n += _scrollSpeed;
  } else {
    _n = 0;
    _lastDrawOffset = -1;
    _startTick = now;
    _scrollCount++;
  }
}

void Label::setEnabled(bool state) {
  _enabled = state;
}

//---------------------------------------------------------------------------
// Rotated scrolling label class
RotatedLabel::RotatedLabel(const int16_t x, const int16_t y, const int16_t h, const u16_t fontColor,
                           const u16_t bgColor, const u16_t fontSize, const float scrollSpeed,
                           const Align textAlign) {
  _x = x;
  _y = y;
  _labelHeight = h;
  _fontColor = fontColor;
  _bgColor = bgColor;
  _fontSize = fontSize;
  _scrollSpeed = scrollSpeed;
  _textAlign = textAlign;
}

void RotatedLabel::prepareCaption(const String& newCaption) {
  if (_caption != newCaption || _sprite.width() == 0) {
    _enabled = false;
    _caption = newCaption;
    _sprite.deleteSprite();

    OpenFontRender ofr;
    LGFX_Sprite source(&lcd);
    String renderCaption = _caption;

    ofr.setUseRenderTask(false);
    if (ofr.loadFont(fontMain, sizeof(fontMain)) != 0) return;
    ofr.setFontSize(_fontSize);
    _textWidth = ofr.getTextWidth(_caption.c_str());
    _devWidth = ofr.getTextWidth(TITLE_DEVIDER) + ofr.getTextWidth("/");

    _sprite.setPsram(true);
    source.setPsram(true);

    _isScrolling = _textWidth > _labelHeight;
    if (_isScrolling) {
      renderCaption += TITLE_DEVIDER;
    }
    const int sourceWidth = _isScrolling ? _textWidth + _devWidth : std::max(1, (int)_textWidth);
    const int targetHeight = _isScrolling ? sourceWidth : std::max(1, (int)_labelHeight);
    if (source.createSprite(sourceWidth, _fontSize) == nullptr ||
        _sprite.createSprite(_fontSize, targetHeight) == nullptr) return;

    source.fillSprite(_bgColor);
    _sprite.fillSprite(_bgColor);

    ofr.setDrawer(source);
    ofr.setFontColor(_fontColor, _bgColor);
    ofr.setAlignment(Align::TopLeft);
    ofr.setCursor(0, 0);
    ofr.printf("%s", renderCaption.c_str());
    ofr.unloadFont();

    const int32_t rotatedHeight = source.width();
    int32_t dstY = 0;
    if (!_isScrolling && _labelHeight > (u32_t)rotatedHeight) {
      dstY = _labelHeight - rotatedHeight;
    }

    for (int32_t srcY = 0; srcY < source.height(); srcY++) {
      for (int32_t srcX = 0; srcX < source.width(); srcX++) {
        const int32_t dstX = srcY;
        const int32_t dstYPos = dstY + source.width() - 1 - srcX;
        if (dstX >= 0 && dstX < _sprite.width() && dstYPos >= 0 && dstYPos < _sprite.height()) {
          const u16_t color = source.readPixel(srcX, srcY);
          if (kVisualRotate180) {
            _sprite.drawPixel(_sprite.width() - 1 - dstX, _sprite.height() - 1 - dstYPos, color);
          } else {
            _sprite.drawPixel(dstX, dstYPos, color);
          }
        }
      }
    }

    source.deleteSprite();
  }
}

void RotatedLabel::drawPrepared() {
  if (_sprite.width() == 0) return;
  const int32_t initialY = kVisualRotate180
                               ? visualY(_y, _labelHeight)
                               : (int32_t)_y + (int32_t)_labelHeight - _sprite.height();
  const int32_t drawX = visualX(_x, _sprite.width());
  const int32_t clipY = visualY(_y, _labelHeight);
  frameBuffer.setClipRect(drawX, clipY, _sprite.width(), _labelHeight);
  _sprite.pushSprite(&frameBuffer, drawX, initialY);
  frameBuffer.clearClipRect();
  _n = 0;
  _lastDrawOffset = -1;
  _scrollCount = 0;
  _startTick = millis();
  _enabled = true;
}

void RotatedLabel::setCaption(const String& newCaption) {
  prepareCaption(newCaption);
  drawPrepared();
}

void RotatedLabel::update() {
  if (!_enabled || !_isScrolling) return;

  const int32_t scrollLimit = ndConfig.get(CFG_SCROLL);
  if (scrollLimit != SCROLL_INFINITE && _scrollCount >= scrollLimit) return;

  u32_t now = millis();
  if (now - _startTick < SCROLL_DELAY) return;

  const int32_t loopHeight = _sprite.height();
  const int32_t drawOffset = (int32_t)_n;
  const int32_t baseY = kVisualRotate180 ? visualY(_y, _labelHeight)
                                         : (int32_t)_y + (int32_t)_labelHeight - _sprite.height();
  const int32_t drawX = visualX(_x, _sprite.width());
  const int32_t clipY = visualY(_y, _labelHeight);
  if (drawOffset != _lastDrawOffset) {
    lcd.setClipRect(drawX, clipY, _sprite.width(), _labelHeight);
    const int32_t firstY = kVisualRotate180 ? baseY - drawOffset : baseY + drawOffset;
    _sprite.pushSprite(&lcd, drawX, firstY);

    if (drawOffset > loopHeight - (int32_t)_labelHeight) {
      const int32_t secondY =
          kVisualRotate180 ? firstY + loopHeight : baseY + drawOffset - loopHeight;
      _sprite.pushSprite(&lcd, drawX, secondY);
    }
    lcd.clearClipRect();
    _lastDrawOffset = drawOffset;
  }

  if (_n < loopHeight - _scrollSpeed) {
    _n += _scrollSpeed;
  } else {
    _n = 0;
    _lastDrawOffset = -1;
    _startTick = now;
    _scrollCount++;
  }
}

void RotatedLabel::setEnabled(bool state) {
  _enabled = state;
}

static std::atomic<bool> serialFooterPending{false};
static std::atomic<uint32_t> serialYmClock{4000000};
static std::atomic<uint32_t> serialOkiClock{8000000};
static void drawPendingSerialFooter();
static void updatePlayerMidiFooter(const otg_status_t& status);

static void dispUpdateWorker() {
  if (ND::currentMode == MODE_SERIAL) drawPendingSerialFooter();
  switch (disp.currentView) {
    case ViewMode::Player: {  // プレイヤーのとき
      const otg_status_t midiStatus = ND::currentMode == MODE_MIDI ? MIDI.status() : otg_status_t{};
      if (xSemaphoreTake(spFrameBuffer, 0) == pdTRUE) {
        lcd.startWrite();
        if (ND::currentMode == MODE_MIDI && disp.currentView == ViewMode::Player)
          updatePlayerMidiFooter(midiStatus);
        lblTitle.update();
        lblGame.update();
        lblAuthor.update();
        lblSystem.update();
        lblDetail.update();
        lcd.setClipRect(0, 0, LCD_W, LCD_H);
        lcd.endWrite();
        xSemaphoreGive(spFrameBuffer);
      }
      int64_t sec = playerWindow.dispData.time;
      if ((!ND::canPlay && ND::fileFormat != FileFormat::SMF) || ND::isPaused) {
        if (ND::isPaused) {
          // カウントダウン中だけは点滅させず、残り秒数を常時表示する。
          const bool visible = isPlayHoldCountdownActive() || ((millis() / 500) & 1) == 0;
          playerWindow.updateHeader(sec, visible);
        }
        return;
      }
      if (ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ) {
        sec = vgm.getCurrentTimeSec();
      } else if (ND::fileFormat == FileFormat::MDX) {
        sec = MDX.getCurrentTimeSec();
      } else if (ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) {
        sec = zmusicElapsedSeconds();
      } else if (ND::fileFormat == FileFormat::SMF) {
        sec = midiStatus.positionUs / 1000000;
      } else {
        return;
      }

      if (playerWindow.dispData.time != sec) {
        playerWindow.updateHeader(sec);
        playerWindow.dispData.time = sec;
      }
      break;
    }
    case ViewMode::Visual: {  // ビジュアルモードのとき
      if (ND::currentMode == MODE_SERIAL) {
        visualWindow.update();
        return;
      }
      if (ND::fileFormat == FileFormat::SMF) {
        visualWindow.update();
        if (ND::isPaused) {
          const bool visible = isPlayHoldCountdownActive() || ((millis() / 500) & 1) == 0;
          visualWindow.updateHeader(playerWindow.dispData.time, visible);
          return;
        }
        const int64_t sec = MIDI.status().positionUs / 1000000;
        if (playerWindow.dispData.time != sec) {
          visualWindow.updateHeader(sec);
          playerWindow.dispData.time = sec;
        }
        return;
      }
      int64_t sec = playerWindow.dispData.time;
      if (ND::canPlay == false || ND::isPaused) {
        if (ND::isPaused) {
          visualWindow.updateLabels();
          // カウントダウン中だけは点滅させず、残り秒数を常時表示する。
          const bool visible = isPlayHoldCountdownActive() || ((millis() / 500) & 1) == 0;
          visualWindow.updateHeader(sec, visible);
        } else if ((ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) &&
                   zMusicMidiInterrupted()) {
          visualWindow.updateLabels();
        }
        return;
      }
      visualWindow.update();
      if (ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ) {
        sec = vgm.getCurrentTimeSec();
      } else if (ND::fileFormat == FileFormat::MDX) {
        sec = MDX.getCurrentTimeSec();
      } else if (ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) {
        sec = zmusicElapsedSeconds();
      } else {
        return;
      }

      // 秒・テンポ・補正音量の変更をヘッダーに反映する。
      visualWindow.updateHeader(sec);
      if (playerWindow.dispData.time != sec) {
        playerWindow.dispData.time = sec;
      }
      break;
    }
  }
}

static void dispUpdateTask(void* param) {
  while (1) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    while (ulTaskNotifyTake(pdTRUE, 0) > 0) {
      // queue collapse: 最新状態だけ描画
    }
    // Forced RESET redraw must run even when Config/other views suspend the timer.
    if (serialVisualResetPending.exchange(false, std::memory_order_acquire)) {
      xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
      resetVisualHistory();
      if (disp.currentView == ViewMode::Visual) {
        // Visual updates draw directly to LCD; frameBuffer retains the initial
        // screen. Redraw only the existing title sprite (also reset its scroll),
        // then transfer the background, without font loading or sprite allocation.
        lblSongTitle.drawPrepared();
        frameBuffer.pushSprite(0, 0);
        lcd.waitDMA();
      }
      xSemaphoreGive(spFrameBuffer);
      xSemaphoreGive(serialVisualResetDone);
      continue;
    }
    if (disp.stopTimerDrawing) {
      continue;
    }
    dispUpdateWorker();
    if (ND::currentMode == MODE_SERIAL && disp.currentView == ViewMode::Visual) {
      // A slow frame must not turn queued timer notifications into continuous LCD work.
      // Serial visuals are best-effort: leave at least 20 ms free after each frame.
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
}

//---------------------------------------------------------------------------
// 描画更新タイマー処理
void IRAM_ATTR dispTimerHandler(void* param) {
  if (hDispUpdateTask != NULL) {
    xTaskNotifyGive(hDispUpdateTask);
  }
}

/**
 * @brief PNGファイルを開いて配置する
 *
 * @param path      パス
 * @param AA        アンチエイリアス
 * @param toSprite  フレームバッファに配置か直接描画
 * @return true
 * @return false
 */

bool openPNG(String path, bool AA = false, bool toSprite = true) {
  static constexpr int kScreenshotY = 72;
  if (!loadPNG(path, AA)) {
    const String& error = getPNGErrorMessage();
    if (error != "") {
      frameBuffer.setFont(&fonts::Font2);
      frameBuffer.setCursor(0, kScreenshotY + 2);
      frameBuffer.printf("%s", error.c_str());
    }
    return false;
  }

  LGFX_Sprite& pngSprite = getPNGSprite();
  if (toSprite) {
    pngSprite.pushSprite(&frameBuffer, 0, kScreenshotY);
  } else {
    pngSprite.pushSprite(&lcd, 0, kScreenshotY);
  }

  return true;
}

// --------------------------------------------------------------------------
// 画面クラス
bool Disp::init() {
  render.setCacheSize(1, 1, kFontCacheSize);

  if (!lcd.init()) {
    return false;
  }

  lcd.setRotation(0);
  lcd.fillScreen(C_BASEBG);
  lcd.endWrite();

  // 再描画用セマフォ
  spFrameBuffer = xSemaphoreCreateBinary();
  if (!spFrameBuffer) return false;
  xSemaphoreGive(spFrameBuffer);

  // フレームバッファスプライト作成
  frameBuffer.setPsram(true);
  if (!frameBuffer.createSprite(LCD_W, LCD_H)) {
    Serial.println("ERROR: Failed to allocate display framebuffer.");
    return false;
  }

  if (!initPNGRenderer()) {
    return false;
  }

  this->stopTimerDrawing = true;
  hDispUpdateTask = NULL;
  serialVisualResetDone = xSemaphoreCreateBinary();
  if (serialVisualResetDone == nullptr) return false;

  BaseType_t taskOk =
      xTaskCreatePinnedToCore(dispUpdateTask, "dispUpdate", DISP_UPDATE_TASK_STACK, NULL,
                              DISP_UPDATE_TASK_PRIORITY, &hDispUpdateTask, DISP_UPDATE_TASK_CORE);
  if (taskOk != pdPASS || hDispUpdateTask == NULL) {
    Serial.println("ERROR: dispUpdateTask create failed.");
    return false;
  }

  // タイマー生成
  hDispTimer = xTimerCreate("DISP_TIMER", DISP_TIMER_INTERVAL, pdTRUE, NULL, dispTimerHandler);
  xTimerStart(hDispTimer, 0);

  return true;
}

void Disp::startTimer() {
  xTimerStart(hDispTimer, 0);
}

void Disp::stopTimer() {
  xTimerStop(hDispTimer, 0);
}

bool tryLockDrawing() {
  return xSemaphoreTake(spFrameBuffer, 0) == pdTRUE;
}

void lockDrawing() {
  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
}

void unlockDrawing() {
  xSemaphoreGive(spFrameBuffer);
}

Disp disp;

//---------------------------------------------------------------------------
// プレイヤー画面クラス
void PlayerWindow::init() {
}

static constexpr int kPlayerFooterY = 267;
static constexpr int kPlayerFooterHeight = LCD_H - kPlayerFooterY;
static constexpr int kPlayerFooterChip1Y = kPlayerFooterY + 3;
static constexpr int kPlayerFooterChip2Y = kPlayerFooterY + 20;
static constexpr int kPlayerFooterChip3Y = kPlayerFooterY + 37;

static const char* shownMidiConnection = "";

static const char* midiConnectionLabel(const otg_status_t& status) {
  if (status.state == OTG_STATE_ERROR || status.error != ESP_OK)
    return "USB Error";
  if (status.outputReady) {
    if (status.smfPort == SMF_PORT_AUTO) return "MIDI A / B";
    return status.smfPort == SMF_PORT_B ? "MIDI B" : "MIDI A";
  }
  if (status.state == OTG_STATE_CONNECTED &&
      (status.device == OTG_DEVICE_MIDI_NO_OUT || status.device == OTG_DEVICE_MIDI_IN))
    return "MIDI Output Unavailable";
  return "No MIDI";
}

static void drawPlayerMidiFooter(const char* label) {
  static constexpr int x = 27;
  static constexpr int y = kPlayerFooterChip3Y + 1;
  static constexpr int width = LCD_W - x - 2;
  static constexpr int height = 14;
  frameBuffer.fillRect(x, y, width, height, C_DARK);
  disp.render.setDrawer(frameBuffer);
  disp.render.loadFont(nimbusBold, sizeof(nimbusBold));
  disp.render.setFontSize(13);
  disp.render.setFontColor(C_YELLOW, C_DARK);
  disp.render.setAlignment(Align::TopLeft);
  disp.render.setCursor(x, y);
  disp.render.printf("%s", label);
  disp.render.unloadFont();
  shownMidiConnection = label;
}

static void updatePlayerMidiFooter(const otg_status_t& status) {
  // 曲の機種名は事前スキャンで確定済み。ここでは接続状態だけを更新する。
  const char* label = midiConnectionLabel(status);
  if (strcmp(shownMidiConnection, label) == 0) return;
  drawPlayerMidiFooter(label);
  lcd.setClipRect(27, kPlayerFooterChip3Y + 1, LCD_W - 29, 14);
  frameBuffer.pushSprite(0, 0);
  lcd.clearClipRect();
}

static void drawPlayerFooterBackground() {
  frameBuffer.fillRoundRect(1, kPlayerFooterY, LCD_W - 2, kPlayerFooterHeight, 2, C_DARK);
}

static void drawPlayerFooterChips(const String& chip0, const String& chip1) {
  frameBuffer.fillRoundRect(6, kPlayerFooterChip1Y, 17, 14, 2, C_FOOTER_ACTIVE);
  frameBuffer.fillRoundRect(6, kPlayerFooterChip2Y, 17, 14, 2, C_FOOTER_ACTIVE);
  frameBuffer.fillRoundRect(6, kPlayerFooterChip3Y, 17, 14, 2, C_FOOTER_ACTIVE);

  disp.render.setFontSize(13);
  disp.render.setFontColor(C_YELLOW, C_DARK);
  disp.render.setCursor(27, kPlayerFooterChip1Y + 1);
  disp.render.printf("%s", chip0.c_str());
  disp.render.setCursor(27, kPlayerFooterChip2Y + 2);
  disp.render.printf("%s", chip1.c_str());
  disp.render.setCursor(27, kPlayerFooterChip3Y + 2);
  disp.render.printf("--");

  disp.render.setFontColor(C_LIGHTGRAY, C_FOOTER_INACTIVE);
  disp.render.setCursor(11, kPlayerFooterChip1Y + 1);
  disp.render.printf("1");
  disp.render.setCursor(11, kPlayerFooterChip2Y + 2);
  disp.render.printf("2");
  disp.render.setCursor(11, kPlayerFooterChip3Y + 2);
  disp.render.printf("3");
}

static void drawModeBackground() {
  frameBuffer.fillSprite(C_BASEBG);
  frameBuffer.fillRect(0, 0, LCD_W, 19, C_HEADER);
  // frameBuffer.fillRect(0, 75, LCD_W, 125, C_DARK);
  drawPlayerFooterBackground();
}

void PlayerWindow::drawBG() {  // 背景描画
  drawModeBackground();
  const bool useMdxIcons = ND::fileFormat == FileFormat::MDX || ND::fileFormat == FileFormat::ZMD2 ||
                           ND::fileFormat == FileFormat::ZMS2 || ND::fileFormat == FileFormat::SMF;
  if (ND::currentMode != MODE_SERIAL && useMdxIcons) {
    frameBuffer.pushImage(7, kPlayerDetailsY, ICONS_WIDTH, ICONS_HEIGHT, icons_mdx);
  } else {
    frameBuffer.pushImage(7, kPlayerDetailsY, ICONS_WIDTH, ICONS_HEIGHT, icons2_vgm);
  }
}

static void drawFolderTrackCount(uint32_t number, uint32_t count) {
  if (number == 0 || count == 0) return;

  disp.render.setFontSize(14);
  disp.render.setFontColor(C_GRAY, C_HEADER);
  disp.render.setCursor(LCD_W - 3, 4);
  disp.render.setAlignment(Align::TopRight);
  disp.render.printf("%02u/%02u", static_cast<unsigned>(number), static_cast<unsigned>(count));
}

void PlayerWindow::redraw() {  // プレーヤー描画
  if (ND::currentMode == MODE_SERIAL) {
    serialModeDraw();
    return;
  }

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);

  disp.stopTimerDrawing = true;
  drawBG();
  disp.render.setUseRenderTask(false);
  disp.render.setDrawer(frameBuffer);
  disp.render.setAlignment(Align::TopLeft);

  // シャッフルアイコン
  if (ndConfig.get(CFG_SHUFFLE) != TRANDOM_NO) {
    disp.render.loadFont(fontMain, sizeof(fontMain));
    disp.render.setCursor(3, 2);
    disp.render.setFontSize(16);
    disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
    disp.render.printf("丂");
    disp.render.unloadFont();
  }

  disp.render.loadFont(nimbusBold, sizeof(nimbusBold));
  drawPlayerFooterChips(dispData.chip0, dispData.chip1);

  drawFolderTrackCount(dispData.no, dispData.maxFiles);
  disp.render.setFontSize(14);

  disp.render.setAlignment(Align::TopCenter);
  disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
  disp.render.setCursor(LCD_W / 2, 4);
  char timestamp[24];
  formatTimestamp(timestamp, sizeof(timestamp), dispData.time);
  disp.render.printf("%s", timestamp);

  disp.render.setFontSize(13);
  if (dispData.compressed) {
    disp.render.setFontColor(C_LIME, C_HEADER);
  } else if (dispData.type == "MDX") {
    disp.render.setFontColor(C_MDX, C_HEADER);
  } else if (ndFile.accessMode == ACCESS_CACHE) {
    disp.render.setFontColor(C_CYAN, C_HEADER);
  } else {
    disp.render.setFontColor(C_ORANGE, C_HEADER);
  }
  // シャッフルアイコン分ずらす
  if (ndConfig.get(CFG_SHUFFLE) != TRANDOM_NO) {
    disp.render.setCursor(22, 4);
  } else {
    disp.render.setCursor(4, 4);
  }

  disp.render.setAlignment(Align::TopLeft);
  disp.render.printf(dispData.type.c_str());

  disp.render.unloadFont();
  if (ND::currentMode == MODE_MIDI) drawPlayerMidiFooter(midiConnectionLabel(MIDI.status()));

  // ready中に生成済みなら、ここではPSRAMスプライトの転送だけで済む。
  // 言語設定が変わっていた場合に限り、この場で作り直す。
  preparePlayerLabels(dispData);
  prepareVisualSongTitle(dispData);
  drawPreparedPlayerLabels();

  // Snapshot
  // 1) snap/[finemame].png
  // 2) snap/[songno].png
  // 3) ***.png

  if (const Node* node = ndFile.currentNode) {
    const String currentDir = fileTree.getFullPath(node->parent);
    const String prefix = currentDir == "/" ? String() : currentDir;
    if (node->pngName && *node->pngName) {
      openPNG(prefix + "/snap/" + node->pngName, true, true);
    } else if (node->parent->pngName && *node->parent->pngName) {
      openPNG(prefix + "/" + node->parent->pngName, true, true);
    }
  }

  frameBuffer.pushSprite(0, 0);
  disp.stopTimerDrawing = false;
  xSemaphoreGive(spFrameBuffer);
}

// シリアルモードを表示
static void setSerialModeLabels() {
  if (ndConfig.get(CFG_LANG) == LANG_JA) {
    lblTitle.prepareCaption("シリアルモード");
  } else {
    lblTitle.prepareCaption("Serial Mode");
  }
  lblGame.prepareCaption(String("NDSIF v") + ndsif::VERSION);
  lblAuthor.prepareCaption("--");
  lblSystem.prepareCaption("YM2151 / M6258");
  lblDetail.prepareCaption("--");
  drawPreparedPlayerLabels();
}

// Caller holds spFrameBuffer and selects frameBuffer as the font drawer.
static void drawSerialModeFooter() {
  drawPlayerFooterBackground();
  disp.render.setAlignment(Align::TopLeft);
  disp.render.loadFont(nimbusBold, sizeof(nimbusBold));
  drawPlayerFooterChips(
      ND::formatChipName(static_cast<si5351Freq_t>(serialYmClock.load(std::memory_order_relaxed)),
                         CHIP_YM2151),
      ND::formatChipName(static_cast<si5351Freq_t>(serialOkiClock.load(std::memory_order_relaxed)),
                         CHIP_OKIM6258));
  disp.render.unloadFont();
}

void serialModeUpdateFooter() {
  // Called by the receive task: enqueue only, never wait for LCD/font rendering.
  serialYmClock.store(ND::freq[0], std::memory_order_relaxed);
  serialOkiClock.store(ND::freq[1], std::memory_order_relaxed);
  serialFooterPending.store(true, std::memory_order_release);
}

static void drawPendingSerialFooter() {
  if (!serialFooterPending.load(std::memory_order_acquire) ||
      disp.currentView != ViewMode::Player || xSemaphoreTake(spFrameBuffer, 0) != pdTRUE)
    return;
  serialFooterPending.exchange(false, std::memory_order_acquire);
  if (ND::currentMode == MODE_SERIAL && disp.currentView == ViewMode::Player) {
    disp.render.setUseRenderTask(false);
    disp.render.setDrawer(frameBuffer);
    drawSerialModeFooter();
    lcd.setClipRect(0, kPlayerFooterY, LCD_W, kPlayerFooterHeight);
    frameBuffer.pushSprite(0, 0);
    lcd.clearClipRect();
  }
  xSemaphoreGive(spFrameBuffer);
}

static void drawUsbModeIcon() {
  frameBuffer.pushImage(LCD_W - 2 - USB_ICON_WIDTH, 2, USB_ICON_WIDTH, USB_ICON_HEIGHT, usb_icon);
}

void serialModeDraw() {
  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  disp.stopTimerDrawing = true;
  playerWindow.drawBG();
  disp.render.setUseRenderTask(false);
  disp.render.setDrawer(frameBuffer);
  drawUsbModeIcon();

  drawSerialModeFooter();

  setSerialModeLabels();

  frameBuffer.pushSprite(0, 0);
  disp.stopTimerDrawing = false;
  xSemaphoreGive(spFrameBuffer);
}

static constexpr int kPlaybackTimestampWidth = 50;
static constexpr int kPlaybackTimestampHeight = 14;
static constexpr int kPlaybackTimestampX = (LCD_W - kPlaybackTimestampWidth) / 2;
static constexpr int kPlaybackTimestampY = 4;
static LGFX_Sprite playbackTimestamp(&lcd);

// Call with spFrameBuffer held.
static bool renderPlaybackTimestamp(int64_t sec, bool visible) {
  if (playbackTimestamp.width() == 0) {
    playbackTimestamp.setPsram(false);
    if (playbackTimestamp.createSprite(kPlaybackTimestampWidth, kPlaybackTimestampHeight) ==
        nullptr) {
      playbackTimestamp.setPsram(true);
      if (playbackTimestamp.createSprite(kPlaybackTimestampWidth, kPlaybackTimestampHeight) ==
          nullptr) return false;
    }
  }

  playbackTimestamp.fillSprite(C_HEADER);
  if (visible) {
    char timestamp[24];
    formatTimestamp(timestamp, sizeof(timestamp), sec);
    disp.render.setDrawer(playbackTimestamp);
    disp.render.setAlignment(Align::TopCenter);
    if (disp.render.loadFont(nimbusBold, sizeof(nimbusBold)) != 0) return false;
    disp.render.setFontSize(14);
    disp.render.setFontColor(TFT_WHITE);
    disp.render.setCursor(kPlaybackTimestampWidth / 2, 0);
    disp.render.printf("%s", timestamp);
    disp.render.unloadFont();
  }
  return true;
}

void tDispData::setMidiDevices(uint32_t devices) {
  String names;
  for (unsigned i = 0; const char* name = midi_device_name(devices, i); ++i) {
    if (i) names += " / ";
    names += name;
  }
  authorEn = names.isEmpty() ? "Generic MIDI data" : names.c_str();
  authorJp = names.isEmpty() ? "汎用MIDIデータ" : names.c_str();
}

void PlayerWindow::updateDisp(tDispData data) {
  dispData.authorEn = data.authorEn;
  dispData.authorJp = data.authorJp;
  dispData.chip0 = data.chip0;
  dispData.chip1 = data.chip1;
  dispData.date = data.date;
  dispData.gameEn = data.gameEn;
  dispData.gameJp = data.gameJp;
  dispData.no = data.no;
  dispData.maxFiles = data.maxFiles;
  dispData.systemEn = data.systemEn;
  dispData.systemJp = data.systemJp;
  dispData.trackEn = data.trackEn;
  dispData.trackJp = data.trackJp;
  dispData.type = data.type;
  dispData.compressed = data.compressed;
  dispData.usesBothPorts = data.usesBothPorts;
  dispData.time = 0;

  if (disp.currentView == ViewMode::Player) {
    playerWindow.redraw();
  } else if (disp.currentView == ViewMode::Visual) {
    visualWindow.draw();
  }
}

// ヘッダ更新。ticksToWait が 0 の通常更新は、描画中なら捨てて次回更新へ回す。
void PlayerWindow::updateHeader(int64_t sec, bool visible, uint32_t ticksToWait) {
  if (xSemaphoreTake(spFrameBuffer, ticksToWait) != pdTRUE) {
    return;
  }

  if (renderPlaybackTimestamp(sec, visible)) {
    playbackTimestamp.pushSprite(kPlaybackTimestampX, kPlaybackTimestampY);
  }
  xSemaphoreGive(spFrameBuffer);
}

// イベント処理
void PlayerWindow::eventHandler(event event) {
  if (ND::currentMode == MODE_SERIAL) {
    if (event == event::Left) {
      visualWindow.show();
    } else if (event == event::Option || event == event::Menu) {
      cfgWindow.show();
    }
    return;
  }

  switch (event) {
    case event::Up: {
      break;
    }
    case event::Down: {
      break;
    }
    case event::Left: {
      visualWindow.show();
      break;
    }
    case event::Right: {
      break;
    }
    case event::Option: {
      cfgWindow.show();
      break;
    }
    case event::Menu: {
      browserWindow.show();
      break;
    }
    case event::EncClick: {
      browserWindow.show();
      break;
    }
  }
}

void PlayerWindow::show() {
  ScopedEncoderDisable encoderGuard;
  disp.currentView = ViewMode::Player;
  disp.lastView = ViewMode::Player;
  if (ND::currentMode != MODE_SERIAL) {
    ndConfig.saveLastView(LAST_VIEW_PLAYER);
  }
  redraw();
  disp.stopTimerDrawing = false;  // タイマー描画更新再開
}

PlayerWindow playerWindow = PlayerWindow();

//---------------------------------------------------------------------------
// 設定画面クラス
// 項目描画用
ConfigPanelRenderer configRenderer;
static Panel pnlConfig = Panel(0, 26, LCD_W, 264, CFG_ITEM_HEIGHT, &configRenderer);

// Keep one font loaded for the entire panel update to reuse its glyph cache.
class ScopedConfigFont {
 public:
  ScopedConfigFont() {
    disp.render.setUseRenderTask(false);
    disp.render.loadFont(fontMain, sizeof(fontMain));
  }
  ~ScopedConfigFont() {
    disp.render.unloadFont();
  }
};

static void pushConfigFrame() {
  if (ND::currentMode != MODE_SERIAL) {
    frameBuffer.pushSprite(0, 0);
    return;
  }
  // Configuration runs on both the input core and loop core (encoder).
  // Finish each small SPI transfer before sleeping so USB and audio service
  // can run even during continuous scrolling. Do not yield holding an LCD
  // transaction or leave DMA reading a buffer that the next update modifies.
  constexpr int stripHeight = 16;
  for (int y = 0; y < LCD_H; y += stripHeight) {
    lcd.setClipRect(0, y, LCD_W, (LCD_H - y < stripHeight ? LCD_H - y : stripHeight));
    frameBuffer.pushSprite(0, 0);
    lcd.waitDMA();
    vTaskDelay(1);
  }
  lcd.clearClipRect();
}

void ConfigPanelRenderer::onDrawItem(LGFX_Sprite& target, int itemIndex, int x, int y, int width,
                                     bool selected) {
  cfgWindow.drawItem(target, itemIndex, x, y, width, selected);
}

void ConfigPanelRenderer::onClick(int itemIndex) {
}

void CFGWindow::init() {
  _sprite.createSprite(LCD_W, CFG_ITEM_HEIGHT);
  _sprFooter.createSprite(120, 23);

  // ヘッダーの初期化
  initHeaders();
}

// ヘッダ部初期化
void CFGWindow::initHeaders() {
  // スプライトが既に初期化されているかチェック
  if (_sprHeaderJP.width() > 0 && _sprHeaderEN.width() > 0) return;

  // 日本語ヘッダー作成
  _sprHeaderJP.setPsram(true);
  _sprHeaderJP.createSprite(LCD_W, 26);
  _sprHeaderJP.fillSprite(C_HEADER);
  _sprHeaderJP.pushImage(146, 3, CFG_ICON_WIDTH, CFG_ICON_HEIGHT, cfgIcon);

  disp.render.setDrawer(_sprHeaderJP);
  disp.render.setAlignment(Align::TopLeft);
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setFontSize(17);
  disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
  disp.render.setCursor(6, 4);
  disp.render.printf("設定");
  disp.render.unloadFont();

  // 英語ヘッダー作成
  _sprHeaderEN.setPsram(true);
  _sprHeaderEN.createSprite(LCD_W, 26);
  _sprHeaderEN.fillSprite(C_HEADER);
  _sprHeaderEN.pushImage(146, 3, CFG_ICON_WIDTH, CFG_ICON_HEIGHT, cfgIcon);

  disp.render.setDrawer(_sprHeaderEN);
  disp.render.setAlignment(Align::TopLeft);
  // disp.render.loadFont(nimbusBold, sizeof(nimbusBold));
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setFontSize(16);
  disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
  disp.render.setCursor(6, 4);
  disp.render.printf("Settings");
  disp.render.unloadFont();
}

void CFGWindow::eventHandler(event event) {
  if (disp.currentView == ViewMode::Config) {
    // オプションモードはイベント振り直し
    if (_isOptionMode) {
      if (event == event::Up) {
        event = event::Left;
      } else if (event == event::Down) {
        event = event::Right;
      }
    }

    switch (event) {
      case event::Option: {
        this->show();
        break;
      }
      case event::Close: {
        // Serial.printf("CFG Window::Close event.\n");
        this->close();
        if (ND::currentMode == MODE_SERIAL) {
          if (_returnView == ViewMode::Visual)
            visualWindow.show();
          else
            playerWindow.show();
          break;
        }
        if (ndConfig.get(CFG_CONTROL) == CTRL_2) {
          visualWindow.show();
          break;
        }
        switch (_returnView) {
          case ViewMode::Player:
            playerWindow.show();
            break;
          case ViewMode::Visual:
            visualWindow.show();
            break;
          case ViewMode::Browser:
            browserWindow.show();
            break;
          default:
            visualWindow.show();
            break;
        }
        break;
      }
      case event::Up: {
        moveSelection(-1);
        break;
      }
      case event::Down: {
        moveSelection(1);
        break;
      }
      case event::Left: {
        if (ndConfig.items[this->currentItemIndex].index != 0) {
          int prevRandom = ndConfig.get(CFG_SHUFFLE);
          ndConfig.items[this->currentItemIndex].index--;

          // シャッフル設定の切り替え時は、シャッフルステートをリセット
          const tConfig changedItem = ndConfig.configAt(this->currentItemIndex);
          if (changedItem == CFG_SHUFFLE && prevRandom != ndConfig.get(CFG_SHUFFLE)) {
            ndFile.resetRandomSession();
          }

          // 言語はすぐ再描画
          if (changedItem == CFG_LANG) {
            drawPanelView();
          } else {
            refreshCurrentItem();
          }
          ndConfig.applyCfg();
          _isChanged = true;
        }
        break;
      }
      case event::Right: {
        if (ndConfig.items[this->currentItemIndex].index !=
            ndConfig.items[this->currentItemIndex].optionValues.size() - 1) {
          int prevRandom = ndConfig.get(CFG_SHUFFLE);
          ndConfig.items[this->currentItemIndex].index++;

          // シャッフル設定の切り替え時は、シャッフルステートをリセット
          const tConfig changedItem = ndConfig.configAt(this->currentItemIndex);
          if (changedItem == CFG_SHUFFLE && prevRandom != ndConfig.get(CFG_SHUFFLE)) {
            ndFile.resetRandomSession();
          }

          // 言語はすぐ再描画
          if (changedItem == CFG_LANG) {
            drawPanelView();
          } else {
            refreshCurrentItem();
          }
          ndConfig.applyCfg();
          _isChanged = true;
        }
        break;
      }
      case event::Menu: {
        this->close();
        if (ND::currentMode == MODE_SERIAL) {
          playerWindow.show();
        } else {
          browserWindow.show();
        }
        break;
      }
      case event::EncClick: {
        _isOptionMode = !_isOptionMode;
        /*
        if (_isOptionMode) {
          Serial.printf("オプションモード ON\n");
        } else {
          Serial.printf("オプションモード OFF\n");
        }
        */
        refreshCurrentItem();
        break;
      }
    }
  }
}

int CFGWindow::getItemCount() const {
  return ndConfig.items.size();
}

void CFGWindow::drawPanelView() {
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  if (currentItemIndex < 0) {
    currentItemIndex = 0;
  } else if (currentItemIndex >= itemCount) {
    currentItemIndex = itemCount - 1;
  }

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  {
    ScopedConfigFont font;

    frameBuffer.fillSprite(TFT_WHITE);

    if (ndConfig.get(CFG_LANG) == LANG_JA) {
      _sprHeaderJP.pushSprite(&frameBuffer, 0, 0);
    } else {
      _sprHeaderEN.pushSprite(&frameBuffer, 0, 0);
    }

    frameBuffer.fillRoundRect(124, 293, 42, 23, 2, C_FOOTER_ACTIVE);

    disp.render.setDrawer(frameBuffer);
    disp.render.setAlignment(Align::TopCenter);
    disp.render.setFontColor(C_LIGHTGRAY, C_FOOTER_ACTIVE);

    disp.render.setFontSize(17);
    disp.render.setCursor(124 + 42 / 2, 297);
    disp.render.printf("OK");

    disp.render.setAlignment(Align::TopLeft);
    pnlConfig.setItemCount(itemCount);
    pnlConfig.currentIndex = currentItemIndex;
    pnlConfig.ensureVisible();
    pnlConfig.invalidate();
    pnlConfig.update(frameBuffer);
    currentItemIndex = pnlConfig.currentIndex;

    drawFooter(true);
  }
  pushConfigFrame();
  xSemaphoreGive(spFrameBuffer);
}

void CFGWindow::refreshPanel() {
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  if (currentItemIndex < 0) {
    currentItemIndex = 0;
  } else if (currentItemIndex >= itemCount) {
    currentItemIndex = itemCount - 1;
  }

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  {
    ScopedConfigFont font;
    pnlConfig.setItemCount(itemCount);
    pnlConfig.currentIndex = currentItemIndex;
    pnlConfig.invalidate();
    pnlConfig.update(frameBuffer);
    currentItemIndex = pnlConfig.currentIndex;
    drawFooter(true);
  }
  pushConfigFrame();
  xSemaphoreGive(spFrameBuffer);
}

void CFGWindow::refreshCurrentItem() {
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  if (currentItemIndex < 0) {
    currentItemIndex = 0;
  } else if (currentItemIndex >= itemCount) {
    currentItemIndex = itemCount - 1;
  }

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  {
    ScopedConfigFont font;
    pnlConfig.setItemCount(itemCount);
    pnlConfig.currentIndex = currentItemIndex;
    pnlConfig.ensureVisible();
    currentItemIndex = pnlConfig.currentIndex;

    const int itemY = pnlConfig.y + currentItemIndex * CFG_ITEM_HEIGHT - pnlConfig.scrollTop;
    const bool fullyVisible =
        itemY >= pnlConfig.y && itemY + CFG_ITEM_HEIGHT <= pnlConfig.y + pnlConfig.height;

    if (fullyVisible) {
      drawItem(frameBuffer, currentItemIndex, pnlConfig.x, itemY, pnlConfig.itemWidth(), true);
      _sprite.pushSprite(&lcd, pnlConfig.x, itemY);

      drawFooter(true);
      _sprFooter.pushSprite(&lcd, 0, 293);
    } else {
      pnlConfig.invalidate();
      pnlConfig.update(frameBuffer);
      drawFooter(true);
      pushConfigFrame();
    }
    lcd.waitDMA();
  }
  xSemaphoreGive(spFrameBuffer);
}

void CFGWindow::selectItem(int index) {
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  if (index < 0) index = 0;
  if (index >= itemCount) index = itemCount - 1;

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  {
    ScopedConfigFont font;
    currentItemIndex = index;
    pnlConfig.setItemCount(itemCount);
    pnlConfig.currentIndex = currentItemIndex;
    pnlConfig.ensureVisible();
    pnlConfig.update(frameBuffer);
    currentItemIndex = pnlConfig.currentIndex;
    drawFooter(true);
  }
  pushConfigFrame();
  xSemaphoreGive(spFrameBuffer);
}

void CFGWindow::moveSelection(int delta) {
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  int nextIndex = currentItemIndex + delta;
  if (nextIndex < 0) {
    nextIndex = 0;
  } else if (nextIndex >= itemCount) {
    nextIndex = itemCount - 1;
  }

  if (nextIndex == currentItemIndex) return;
  selectItem(nextIndex);
}

void CFGWindow::drawItem(LGFX_Sprite& target, int index, int x, int y, int width, bool selected) {
  if (index < 0 || index >= ndConfig.items.size() || width <= 0) return;

  if (_sprite.width() != width || _sprite.height() != CFG_ITEM_HEIGHT) {
    _sprite.createSprite(width, CFG_ITEM_HEIGHT);
  }

  int titleTextColor = C_DARK;
  int optionTextColor = C_MID;
  int backgroundColor = TFT_WHITE;
  int borderColor = C_BORDER;

  if (selected) {
    titleTextColor = TFT_WHITE;
    optionTextColor = C_YELLOW;
    backgroundColor = C_LV_PEAK;  // C_ACCENT_DARK;
    if (_isOptionMode) {
      titleTextColor = TFT_WHITE;
      optionTextColor = C_YELLOW;
      backgroundColor = C_HEADERSUB;
      borderColor = C_ACCENT_DARK;
    }
  }

  OpenFontRender& ofr = disp.render;
  ofr.setDrawer(_sprite);

  String label;
  String option;
  int fontSize;
  if (ndConfig.get(CFG_LANG) == LANG_JA) {
    fontSize = 17;
    label = ndConfig.items[index].labelJp;
    option = ndConfig.items[index].optionsJp[ndConfig.items[index].index];
  } else {
    fontSize = 16;
    label = ndConfig.items[index].labelEn;
    option = ndConfig.items[index].optionsEn[ndConfig.items[index].index];
  }

  _sprite.fillSprite(backgroundColor);
  _sprite.drawLine(0, CFG_ITEM_HEIGHT - 1, width - 1, CFG_ITEM_HEIGHT - 1, borderColor);
  /*if (selected && _isOptionMode) {
    _sprite.drawRect(0, 0, width, CFG_ITEM_HEIGHT, borderColor);
    _sprite.drawRect(1, 1, width - 2, CFG_ITEM_HEIGHT - 2, borderColor);
  }*/
  ofr.setFontSize(fontSize);
  ofr.setAlignment(Align::TopLeft);
  ofr.setFontColor(titleTextColor, backgroundColor);
  ofr.setCursor(5, (CFG_ITEM_HEIGHT - fontSize) / 2);
  ofr.printf("%s", label.c_str());

  ofr.setFontColor(optionTextColor, backgroundColor);
  ofr.setAlignment(Align::TopRight);
  ofr.setCursor(width - 5, (CFG_ITEM_HEIGHT - fontSize) / 2);
  ofr.printf("%s", option.c_str());

  _sprite.pushSprite(&target, x, y);
  if (ND::currentMode == MODE_SERIAL) vTaskDelay(1);
}

void CFGWindow::drawFooter(bool toFrameBuffer) {
  bool up, down, left, right;
  int color;

  _sprFooter.fillSprite(TFT_WHITE);

  up = !_isOptionMode && (this->currentItemIndex != 0);
  down = !_isOptionMode && (this->currentItemIndex != ndConfig.items.size() - 1);
  left = (ndConfig.items[this->currentItemIndex].index != 0);
  right = (ndConfig.items[this->currentItemIndex].index !=
           ndConfig.items[this->currentItemIndex].optionValues.size() - 1);

  _sprFooter.fillRoundRect(4, 0, 27, 23, 2, left ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
  _sprFooter.fillRoundRect(33, 0, 27, 23, 2, color = up ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
  _sprFooter.fillRoundRect(64, 0, 27, 23, 2, color = down ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
  _sprFooter.fillRoundRect(93, 0, 27, 23, 2, color = right ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
  if (left) {
    _sprFooter.pushImage(12, 6, CFG_ICON_ARROR_WIDTH, CFG_ICON_ARROR_HEIGHT, cfgLEFT);
  }
  if (up) {
    _sprFooter.pushImage(41, 6, CFG_ICON_ARROR_WIDTH, CFG_ICON_ARROR_HEIGHT, cfgUP);
  }
  if (down) {
    _sprFooter.pushImage(72, 6, CFG_ICON_ARROR_WIDTH, CFG_ICON_ARROR_HEIGHT, cfgDOWN);
  }
  if (right) {
    _sprFooter.pushImage(101, 6, CFG_ICON_ARROR_WIDTH, CFG_ICON_ARROR_HEIGHT, cfgRIGHT);
  }

  if (toFrameBuffer) {
    _sprFooter.pushSprite(&frameBuffer, 0, 293);
  } else {
    _sprFooter.pushSprite(&lcd, 0, 293);
  }
}

// 表示
void CFGWindow::show() {
  const bool isOpening = disp.currentView != ViewMode::Config;
  if (isOpening) _returnView = disp.currentView;
  _isOptionMode = false;  // オプションモードオフ
  if (isOpening) _isChanged = false;
  ScopedEncoderDisable encoderGuard;
  //
  disp.currentView = ViewMode::Config;
  drawPanelView();
}

void CFGWindow::close() {
  const bool modeChanged = static_cast<tMode>(ndConfig.get(CFG_MODE)) != ND::currentMode;
  if (_isChanged) {
    if (modeChanged) {
      // 動作モード変更時はこの直後に再起動するため、非同期保存を待たずに同期保存する。
      ndConfig.saveCfgNow();
    } else {
      ndConfig.saveCfg();
    }
    _isChanged = false;
  }
  if (modeChanged) {
    ESP.restart();
    return;
  }
}

CFGWindow cfgWindow = CFGWindow();

// ビジュアルウィンドウ
void VisualWindow::init() {
  kVisualRotate180 = ndConfig.get(CFG_VWROTATE) == VW_ROTATE_ON;

  // フレームバッファスプライト作成
  // keyboardBuffer.setPsram(true);
  keyboardBuffer.createSprite(keyboard2Width, keyboard2Height);
  pushPreparedVisualImage(keyboardBuffer, 0, 0, keyboard2Width, keyboard2Height, keyboard2);
  // keyboardBufferSub.setPsram(true);
  keyboardBufferSub.createSprite(keyboard2Width, keyboard2Height);
  cutPanMarkerSprite(panMarkerCenter, 0);
  cutPanMarkerSprite(panMarkerLeft, 1);
  cutPanMarkerSprite(panMarkerRight, 2);
  cutPanMarkerSprite(panMarkerMute, 3);
  for (u8_t i = 0; i < kLevelSpriteCount; i++) {
    cutLevelSprite(i);
  }
  for (u8_t i = 0; i < kNumberSpriteCount; i++) {
    cutNumberSprite(i);
  }
  for (u8_t i = 0; i < kLabelSpriteCount; i++) {
    cutLabelSprite(i);
  }

  createVisualShuffleIconSprite(_sprShuffleOn, C_MDX_ON);
  createVisualShuffleIconSprite(_sprShuffleOff, C_MDX_OFF);

  _sprTime.setPsram(true);
  _sprTime.createSprite(kVisualHeaderFontSize, kVisualTimestampWidth);
  _sprVolumeCorrection.setPsram(true);
  _sprVolumeCorrection.createSprite(kVisualHeaderFontSize, kVisualVolumeWidth);
  _sprTempo.setPsram(true);
  _sprTempo.createSprite(kVisualHeaderFontSize, kVisualTempoWidth);
  visualHeaderWork.setPsram(true);
  visualHeaderWork.createSprite(kVisualHeaderWorkWidth, kVisualHeaderFontSize);
}

void VisualWindow::drawTimestamp(int64_t sec) {
  lockDrawing();
  drawTimestamp(sec, false, true);
  unlockDrawing();
}

void VisualWindow::updateHeader(int64_t sec, bool visible) {
  if (!tryLockDrawing()) return;
  if (disp.currentView == ViewMode::Visual && !disp.stopTimerDrawing) {
    drawTimestamp(sec, false, visible);
    if (ND::canPlay) drawVolumeCorrection(false);
  }
  unlockDrawing();
}

void VisualWindow::drawTimestamp(int64_t sec, bool toFrameBuffer, bool visible) {
  if (ND::currentMode == MODE_SERIAL) visible = false;
  static constexpr int kTempoHidden = -1;
  static constexpr int kTempoNoteOnly = -2;
  int tempoBpm = kTempoHidden;
  if (visible) {
    if (ND::fileFormat == FileFormat::MDX) {
      tempoBpm = MDX.hasExplicitTempo() ? MDX.getTempoBpm() : kTempoNoteOnly;
    } else if (ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) {
      const uint16_t bpm = zmusicTempoBpm();
      tempoBpm = bpm ? bpm : kTempoNoteOnly;
    }
  }

  if (toFrameBuffer || _lastTimestampSec != sec || _lastTimestampVisible != visible) {
    char timestamp[24] = {};
    if (visible) formatTimestamp(timestamp, sizeof(timestamp), sec);
    if (!drawVisualHeaderText(_sprTime, 0, toFrameBuffer, timestamp, Align::TopRight, nimbusBold,
                              sizeof(nimbusBold))) {
      return;
    }
  }

  if (toFrameBuffer || _lastTempoBpm != tempoBpm) {
    char tempo[12] = {};
    if (tempoBpm == kTempoNoteOnly) {
      snprintf(tempo, sizeof(tempo), "♪");
    } else if (tempoBpm != kTempoHidden) {
      snprintf(tempo, sizeof(tempo), "♪%d", tempoBpm);
    }
    if (!drawVisualHeaderText(_sprTempo, kVisualTempoY, toFrameBuffer, tempo, Align::TopLeft,
                              fontMain, sizeof(fontMain))) {
      return;
    }
  }
  _lastTimestampSec = sec;
  _lastTempoBpm = tempoBpm;
  _lastTimestampVisible = visible;
}

void VisualWindow::drawVolumeCorrection(bool toFrameBuffer) {
  int correction = INT8_MIN;
  if (ND::currentMode != MODE_SERIAL) {
    correction = ndFile.getLoadingVolumeCorrectionDb();
    if (correction == INT8_MIN && ND::canPlay) {
      correction = nju72342.getVolumeCorrectionDb();
    }
  }
  if (toFrameBuffer) _lastVolumeCorrectionDb = INT16_MIN;
  if (correction == _lastVolumeCorrectionDb) return;

  char caption[12] = {};
  if (correction != INT8_MIN) {
    snprintf(caption, sizeof(caption), correction == 0 ? "%ddB" : "%+ddB", correction);
  }
  if (drawVisualHeaderText(_sprVolumeCorrection, kVisualVolumeY, toFrameBuffer, caption,
                           Align::TopCenter, fontMain, sizeof(fontMain))) {
    _lastVolumeCorrectionDb = correction;
  }
}

void VisualWindow::draw() {
  // u32_t t0 = millis();

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  // 曲ロード時に開始された描画が画面遷移後まで待機していた場合は、
  // 新しい画面を古いVisual画面で上書きしない。
  if (disp.currentView != ViewMode::Visual) {
    xSemaphoreGive(spFrameBuffer);
    return;
  }

  memset(keyboardSnapshotValid, 0, sizeof(keyboardSnapshotValid));

  // 他画面の描画と競合しない描画ロック内でPlayer用Labelも先行生成する。
  preparePlayerLabels(playerWindow.dispData);
  pushVisualImage(frameBuffer, 0, 0, keyboardWidth, keyboardHeight, keyboard);
  switch (ND::fileFormat) {
    case FileFormat::SMF:
      if (ND::currentMode == MODE_MIDI) {
        pushVisualImage(frameBuffer, 0, LCD_H - midiHeight, midiWidth, midiHeight, midi);
      }
      break;
    case FileFormat::VGM:
    case FileFormat::VGZ:
      drawLabelClip(frameBuffer, kLabelVgm);
      break;
    case FileFormat::MDX:
      drawLabelClip(frameBuffer, kLabelMdx);
      if (MDX.pcm8) drawLabelClip(frameBuffer, kLabelPcm8);
      break;
    case FileFormat::ZMD2:
    case FileFormat::ZMS2:
      drawLabelClip(frameBuffer, kLabelZms);
      if (okim6258.state.zmusicPcmActive) drawLabelClip(frameBuffer, kLabelPcm8);
      break;
    case FileFormat::ZMD3:
    case FileFormat::ZMS3:
      drawLabelClip(frameBuffer, kLabelZms);
      break;
    default:
      break;
  }
  // ready中に生成済みなら、ここでは縦向きスプライトの転送だけで済む。
  prepareVisualSongTitle(playerWindow.dispData);
  lblSongTitle.drawPrepared();

  // シャッフル再生のアイコン表示
  if (ND::currentMode != MODE_SERIAL && ndConfig.get(CFG_SHUFFLE) != TRANDOM_NO) {
    pushVisualSpriteToFrameBuffer(_sprShuffleOn, 154, kVisualShuffleY);
  } else {
    pushVisualSpriteToFrameBuffer(_sprShuffleOff, 154, kVisualShuffleY);
  }

  drawTimestamp(playerWindow.dispData.time, true, ND::currentMode != MODE_SERIAL);
  drawVolumeCorrection(true);
  frameBuffer.pushSprite(0, 0);

  resetVisualHistory();
  xSemaphoreGive(spFrameBuffer);
  // u32_t t1 = millis();
  //  Serial.printf("VisualWindow::draw time: %d ms\n", t1 - t0);
  disp.stopTimerDrawing = false;  // タイマー更新再開, タイマー側のupdateイベントが先に起こるので
}

static tPan getYm2151DisplayPan(u8_t reg) {
  switch (reg & 0xc0) {
    case 0x40:
      return PAN_RIGHT;
    case 0x80:
      return PAN_LEFT;
    case 0xc0:
      return PAN_CENTER;
    default:
      return PAN_MUTE;
  }
}

// 更新処理
void VisualWindow::update() {
  // キー情報更新
  if (disp.currentView == ViewMode::Visual) {
    if (!tryLockDrawing()) return;
    if (disp.currentView != ViewMode::Visual) {
      unlockDrawing();
      return;
    }
    if (ND::currentMode == MODE_MIDI && ND::fileFormat == FileFormat::SMF) {
      updateMidi();
      lblSongTitle.update();
      unlockDrawing();
      return;
    }
    // キーボードのスプライト配置
    keyboardBufferSub.setColor(static_cast<uint16_t>(ndConfig.get(CFG_KEYON)));

    NoteInfo keySnapshot[DEVICE_COUNT][MAX_CHANNELS];
    tPan panSnapshot[16];
    u8_t levelSnapshot[16];
    u8_t noteSnapshot[16];
    u8_t zMusicPcmKeys[8];
    const bool isZMusic = ND::currentMode != MODE_SERIAL &&
                          (ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2);
    u8_t ym2151ChannelMaskSnapshot;
    if (xSemaphoreTake(KeyBoard.keyinfoMutex, 0) != pdTRUE) {
      unlockDrawing();
      return;
    }
    memcpy(keySnapshot, KeyBoard.keyInfo, sizeof(keySnapshot));
    memcpy(panSnapshot, KeyBoard.trackPan, sizeof(panSnapshot));
    memcpy(levelSnapshot, KeyBoard.trackLevel, sizeof(levelSnapshot));
    if (isZMusic) memcpy(zMusicPcmKeys, KeyBoard.trackTone + 8, sizeof(zMusicPcmKeys));
    ym2151ChannelMaskSnapshot = KeyBoard.ym2151ChannelMask;
    // Peak meters are latched one-shot values. Clear the sampled source and let the waterfall
    // decay.
    memset(KeyBoard.trackLevel, 0, sizeof(KeyBoard.trackLevel));
    xSemaphoreGive(KeyBoard.keyinfoMutex);

    if (isZMusic) {
      // PCM8 の自然終了も、再生中のブロック ID を参照して鍵盤に反映する。
      int sampleIds[8];
      portENTER_CRITICAL(&okim6258Mux);
      memcpy(sampleIds, okim6258.state.currentBlockId, sizeof(sampleIds));
      portEXIT_CRITICAL(&okim6258Mux);
      for (int ch = 0; ch < 8; ++ch) {
        const int sample = sampleIds[ch];
        const int key = sample + 9;
        keySnapshot[OKIM6258_KEY][ch] =
            sample >= 0 && sample <= 96 ? NoteInfo{key / 12, key % 12} : NoteInfo{0, 0};
      }
    }

    if (ND::currentMode == MODE_SERIAL) {
      static const int notes[16] = {1, 2, 3, -1, 4, 5, 6, -1, 7, 8, 9, -1, 10, 11, 0, -1};
      memset(keySnapshot, 0, sizeof(keySnapshot));
      memset(levelSnapshot, 0, sizeof(levelSnapshot));
      levelSnapshot[8] = SerialAudio::takeMeterLevel();
      const float clockSemitones =
          12 * log2f(float(serialYmClock.load(std::memory_order_relaxed)) / 3579545.0f);
      for (int ch = 0; ch < 8; ++ch) {
        // Pitch and TL may come from adjacent writes; display follows latest state.
        const uint32_t pitch = FM.visualPitch[ch].load(std::memory_order_relaxed);
        const uint32_t tl = FM.visualTl[ch].load(std::memory_order_relaxed);
        const u8_t kc = pitch, kf = pitch >> 8, slots = pitch >> 16, pan = pitch >> 24;
        const int note = notes[kc & 15];
        if (slots && note >= 0) {
          const float semitone = 12 * (((kc >> 4) & 7) + 1 + ((kc & 15) == 14)) + note +
                                 (kf >> 2) / 64.0f + clockSemitones;
          const int n = int(roundf(semitone));
          if (n >= 12) keySnapshot[YM2151][ch] = {n / 12, n % 12};
        }
        panSnapshot[ch] = getYm2151DisplayPan(pan);
        panSnapshot[ch + 8] = PAN_MUTE;  // Raw ADPCM carries no note/channel metadata.
        levelSnapshot[ch] = ym2151VisualLevel(pitch, tl);
      }
    }

    if (ND::currentMode == MODE_SERIAL) {
      panSnapshot[8] = static_cast<tPan>(SerialAudio::displayPan());
    } else if (ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ ||
               ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) {
      for (int ch = 0; ch < 8; ++ch) {
        const uint32_t pitch = FM.visualPitch[ch].load(std::memory_order_relaxed);
        const u8_t pan = pitch >> 24;
        // ZMDのB5直接書き込みではノート通知がないため、発音中のKC/KFから補う。
        NoteInfo& key = keySnapshot[YM2151][ch];
        if (isZMusic && key.octave == 0 && key.note == 0 && (pitch & 0x000f0000u)) {
          const int kc = pitch & 0x7f;
          const int kf = (pitch >> 10) & 63;
          // KCは4コードごとに3半音。4MHz用の補正を戻し、最寄りの半音に丸める。
          const int n = 15 + (kc / 4) * 3 + (kc % 4) + (kf - 5 + 32) / 64;
          key = {n / 12 - 1, n % 12};
        }
        panSnapshot[ch] = getYm2151DisplayPan(pan);
      }
    }

    for (int i = 0; i < 8; i++) {
      u8_t ymNote = noteInfoToDisplayNoteNo(YM2151, keySnapshot[YM2151][i]);
      if (ymNote != 0xff) {
        heldTrackNote[i] = ymNote;
      }
      noteSnapshot[i] = heldTrackNote[i];

      if (isZMusic) {
        noteSnapshot[i + 8] = zMusicPcmKeys[i];
      } else {
        const u8_t okiNote = noteInfoToDisplayNoteNo(OKIM6258_KEY, keySnapshot[OKIM6258_KEY][i]);
        if (okiNote != 0xff) heldTrackNote[i + 8] = okiNote;
        noteSnapshot[i + 8] = heldTrackNote[i + 8];
      }
    }

    const uint16_t keyColor = static_cast<uint16_t>(ndConfig.get(CFG_KEYON));
    for (int device = 0; device < DEVICE_COUNT; ++device) {
      const bool changed = !keyboardSnapshotValid[device] || keyColor != drawnKeyboardColor ||
                           memcmp(drawnKeyboardNotes[device], keySnapshot[device],
                                  sizeof(keySnapshot[device])) != 0 ||
                           (device == YM2151 && drawnKeyboardMask != ym2151ChannelMaskSnapshot);
      if (!changed) continue;
      keyboardBuffer.pushSprite(&keyboardBufferSub, 0, 0);
      keyboardDrawChannelMask = device == YM2151 ? ym2151ChannelMaskSnapshot : 0;
      drawKeyboard(keyboardBufferSub, static_cast<t_device>(device), keySnapshot[device]);
      keyboardDrawChannelMask = 0;
      pushVisualSpriteToLcd(keyboardBufferSub, device == YM2151 ? 2 : 30, 0);
      memcpy(drawnKeyboardNotes[device], keySnapshot[device], sizeof(keySnapshot[device]));
      keyboardSnapshotValid[device] = true;
    }
    drawnKeyboardMask = ym2151ChannelMaskSnapshot;
    drawnKeyboardColor = keyColor;

    updateMeters(panSnapshot, levelSnapshot, noteSnapshot);
    lblSongTitle.update();
    unlockDrawing();
  }
}

void VisualWindow::updateMeters(const tPan* panSnapshot, const u8_t* levelSnapshot,
                                const u8_t* noteSnapshot) {
  for (int i = 0; i < 16; i++) {
    u8_t displayLevel = updateTrackLevelWaterfall(i, levelSnapshot[i]);
    u8_t peakLevel = updateTrackPeakHold(i);
    if (lastTrackLevel[i] != displayLevel || lastTrackPeak[i] != peakLevel) {
      drawLevel(i, displayLevel, peakLevel);
      lastTrackLevel[i] = displayLevel;
      lastTrackPeak[i] = peakLevel;
    }
    if (lastTrackPan[i] != panSnapshot[i]) {
      drawPan(i, panSnapshot[i]);
      lastTrackPan[i] = panSnapshot[i];
    }
    if (lastTrackNote[i] != noteSnapshot[i]) {
      drawNote(i, noteSnapshot[i]);
      lastTrackNote[i] = noteSnapshot[i];
    }
  }
}

void VisualWindow::updateLabels() {
  if (!tryLockDrawing()) {
    return;
  }

  // MIDI中断時は最後の演奏表示だけを消し、曲名のスクロール位置は維持する。
  if (disp.currentView == ViewMode::Visual && !ND::canPlay &&
      (ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) &&
      zMusicMidiInterrupted() && keyboardSnapshotValid[YM2151]) {
    resetVisualHistory();
    pushVisualSpriteToLcd(keyboardBuffer, 2, 0);
    pushVisualSpriteToLcd(keyboardBuffer, 30, 0);
    for (int i = 0; i < 16; ++i) {
      drawPan(i, i < 8 ? PAN_CENTER : PAN_MUTE);
      drawLevel(i, 0, 0);
      drawNote(i, 0xff);
    }
  }
  // 再生ホールド中も Visual 画面の曲名スクロールだけは止めない。
  lblSongTitle.update();
  unlockDrawing();
}

static void drawVisualKey(LGFX_Sprite& sprite, int oct, int note) {
  // 鍵盤描画位置用定数
  const int notePos[12] = {5, 7, 10, 12, 15, 20, 22, 25, 27, 30, 32, 35};
  const int noteWidth[12] = {4, 3, 4, 3, 4, 4, 3, 4, 3, 4, 3, 4};

  int y = keyboard2Height - ((oct - 1) * 35 + notePos[note]) - 10;
  if (y < 0 || y >= keyboard2Height) {
    return;
  }

  if (noteWidth[note] == 3) {
    fillVisualRect(sprite, 0, y, 15, 3);  // 黒鍵
  } else {
    // keyboard2Width=25 に対して x=15 の白鍵側は 9px 幅が上限。
    fillVisualRect(sprite, 15, y, 10, 4);
    switch (note) {
      case 0:
      case 5:
        fillVisualRect(sprite, 0, y + 1, 15, 3);
        break;
      case 4:
      case 11:
        fillVisualRect(sprite, 0, y, 15, 3);
        break;
      case 2:
      case 7:
      case 9:
        fillVisualRect(sprite, 0, y + 1, 15, 2);
        break;
    }
  }
}

void VisualWindow::updateMidi() {
  otg_smf_visual_t state;
  if (!otg_take_smf_visual(&state)) return;

  // MIDI 21 = A0. The last visible key in the 281-pixel strip is G8.
  constexpr int first = 21, last = 115;
  static uint32_t drawnKeys[4];
  const uint16_t color = static_cast<uint16_t>(ndConfig.get(CFG_KEYON));
  if (!keyboardSnapshotValid[YM2151] || color != drawnKeyboardColor ||
      memcmp(drawnKeys, state.keys, sizeof(drawnKeys)) != 0) {
    keyboardBuffer.pushSprite(&keyboardBufferSub, 0, 0);
    keyboardBufferSub.setColor(color);
    for (int n = first; n <= last; ++n) {
      if (state.keys[n / 32] & (1u << (n & 31))) {
        drawVisualKey(keyboardBufferSub, n / 12 - 1, n % 12);
      }
    }
    pushVisualSpriteToLcd(keyboardBufferSub, 2, 0);
    memcpy(drawnKeys, state.keys, sizeof(drawnKeys));
    drawnKeyboardColor = color;
    keyboardSnapshotValid[YM2151] = true;
  }

  tPan pan[16];
  for (int ch = 0; ch < 16; ++ch) {
    const int p = state.pan[ch];
    pan[ch] = p < 32 ? PAN_LEFT : p > 96 ? PAN_RIGHT : PAN_CENTER;
    const int n = state.note[ch];
    state.note[ch] = n >= first && n <= last ? n - first : 0xff;
  }
  updateMeters(pan, state.level, state.note);
}

// 個別のキーボードを描画する
// 戻り値: true 描画更新した
boolean VisualWindow::drawKeyboard(LGFX_Sprite& sprite, t_device device, const NoteInfo* notes) {
  bool touched = false;
  const uint16_t keyOnColor = static_cast<uint16_t>(ndConfig.get(CFG_KEYON));

  for (int i = 0; i < device_channels[device]; i++) {
    int oct = notes[i].octave;
    int note = notes[i].note;
    if (oct > 0 || (oct == 0 && note > 8)) {  // オクターブ0は A以上
      if (note < 0 || note > 11) {
        continue;
      }

      touched = true;
      const bool masked = device == YM2151 && (keyboardDrawChannelMask & (u8_t)(1u << i));
      sprite.setColor(masked ? C_MASKEDKEY : keyOnColor);
      drawVisualKey(sprite, oct, note);
    }
  }
  return touched;
}

// イベント処理
void VisualWindow::eventHandler(event ev) {
  if (ND::currentMode == MODE_SERIAL && ev == event::Menu) ev = event::Option;
  switch (ev) {
    case event::Option: {
      cfgWindow.show();
      break;
    }
    case event::Close: {
      this->close();
      playerWindow.show();
      break;
    }
    case event::Up: {
      break;
    }
    case event::Down: {
      break;
    }
    case event::Left: {
      break;
    }
    case event::Right: {
      break;
    }
    case event::Menu: {
      this->close();
      browserWindow.show();
      break;
    }
  }
}

boolean VisualWindow::drawPan(u8_t trackNo, tPan pan) {
  LGFX_Sprite* marker = &panMarkerCenter;
  if (pan == PAN_LEFT) {
    marker = &panMarkerLeft;
  } else if (pan == PAN_RIGHT) {
    marker = &panMarkerRight;
  } else if (pan == PAN_MUTE) {
    marker = &panMarkerMute;
  }

  marker->pushSprite(visualX(99, marker->width()), visualY(264 - trackNo * 17, marker->height()));
  return true;
}

boolean VisualWindow::drawLevel(u8_t trackNo, u8_t level, u8_t peakLevel) {
  if (trackNo >= 16) {
    return false;
  }
  if (level >= kLevelSpriteCount) {
    level = kLevelSpriteCount - 1;
  }
  if (peakLevel >= kLevelSpriteCount) {
    peakLevel = kLevelSpriteCount - 1;
  }

  const int y = kLevelDrawBottomY - trackNo * kLevelSpriteHeight;
  const u8_t spriteIndex = (u8_t)((kLevelSpriteCount - 1) - level);
  memcpy(levelWorkBuffer, levelSprite[spriteIndex], sizeof(levelWorkBuffer));

  if (peakLevel > 0) {
    const int peakX = max(1, (int)kPeakLineX0 - ((int)peakLevel - 1) * 2);
    for (int peakY = kPeakLineYTop; peakY <= kPeakLineYBottom; peakY++) {
      const int drawX = kVisualRotate180 ? kLevelSpriteWidth - 1 - peakX : peakX;
      const int drawY = kVisualRotate180 ? kLevelSpriteHeight - 1 - peakY : peakY;
      levelWorkBuffer[drawY * kLevelSpriteWidth + drawX] = C_LV_PEAK;
    }
  }

  pushVisualBufferToLcd(kLevelDrawX, y, kLevelSpriteWidth, kLevelSpriteHeight, levelWorkBuffer);
  return true;
}

boolean VisualWindow::drawNote(u8_t trackNo, u8_t noteNo) {
  if (trackNo >= 16) {
    return false;
  }

  char upperChar = '-';
  char lowerChar = '-';
  if (noteNo <= 96) {
    upperChar = (char)('0' + (noteNo / 10));
    lowerChar = (char)('0' + (noteNo % 10));
  }

  const u8_t upperIndex = getNumberGlyphIndex(upperChar);
  const u8_t lowerIndex = getNumberGlyphIndex(lowerChar);
  const int y = kNoteDrawBottomY - trackNo * kLevelSpriteHeight;

  memcpy(&numberWorkBuffer[0], numberSprite[upperIndex],
         sizeof(u16_t) * kNumberSpriteWidth * kNumberSpriteHeight);
  memcpy(&numberWorkBuffer[kNumberSpriteWidth * kNumberSpriteHeight], numberSprite[lowerIndex],
         sizeof(u16_t) * kNumberSpriteWidth * kNumberSpriteHeight);

  pushVisualBufferToLcd(kNoteDrawX, y, kNumberSpriteWidth, kNumberSpriteHeight * 2,
                        numberWorkBuffer);
  return true;
}

void VisualWindow::show() {
  ScopedEncoderDisable encoderGuard;
  visible = true;
  disp.stopTimerDrawing = true;
  disp.currentView = ViewMode::Visual;
  disp.lastView = ViewMode::Visual;
  if (ND::currentMode != MODE_SERIAL) ndConfig.saveLastView(LAST_VIEW_VISUAL);
  draw();
  disp.stopTimerDrawing = false;
}

void VisualWindow::close() {
  visible = false;
  disp.stopTimerDrawing = true;
}

VisualWindow visualWindow = VisualWindow();

//------------------------------------------------------------------
// フィイルブラウザ画面

// リスト項目描画
BrowserPanelRenderer browserRenderer;
static Panel pnlFiles = Panel(0, 26 + CURRENTDIRHEIGHT, LCD_W, 264 - CURRENTDIRHEIGHT,
                              NODEITEMHEIGHT, &browserRenderer);

void BrowserPanelRenderer::setBrowseDirNode(Node* browseDirNode) {
  _browseDirNode = browseDirNode;
}

bool BrowserPanelRenderer::hasParentEntry() const {
  return _browseDirNode != nullptr && _browseDirNode != fileTree.getRoot() &&
         _browseDirNode->parent != nullptr;
}

Node* BrowserPanelRenderer::getNodeByDisplayIndex(int itemIndex) const {
  int nodeIndex = itemIndex;
  if (hasParentEntry()) {
    if (itemIndex == 0) return nullptr;
    nodeIndex--;
  }

  if (_browseDirNode == nullptr) return nullptr;

  Node* node = _browseDirNode->firstChild;
  for (int i = 0; node && i < nodeIndex; i++) {
    node = node->next;
  }
  return node;
}

// 項目描画処理　
void BrowserPanelRenderer::onDrawItem(LGFX_Sprite& target, int itemIndex, int x, int y, int width,
                                      bool selected) {
  int bg = (itemIndex % 2 != 0) ? C_LISTBG : TFT_WHITE;
  int fg = C_DARK;
  const unsigned short* icon = (itemIndex % 2 != 0) ? icoFolderOdd : icoFolderWhite;
  bool isParentEntry = hasParentEntry() && itemIndex == 0;
  Node* workNode = isParentEntry ? nullptr : getNodeByDisplayIndex(itemIndex);
  Node* playingNode = ndFile.currentNode;
  Node* playingParent = (ndFile.currentNode != nullptr) ? ndFile.currentNode->parent : nullptr;
  bool playing = (workNode == playingNode || workNode == playingParent);

  if (!isParentEntry && !workNode) return;

  if (selected) {
    bg = C_ACCENT_DARK;
    fg = TFT_WHITE;
    icon = icoFolderSelect;
  } else if (playing) {
    bg = C_MID;
    icon = icoFolderGray;
  }
  if (playing) {
    fg = C_YELLOW;
  }

  target.fillRect(x, y, width, NODEITEMHEIGHT, bg);

  if (isParentEntry || workNode->type == NODE_TYPE_DIR) {
    target.pushImage(x + 2, y + 5, 16, 16, icon);
  }

  disp.render.setDrawer(target);
  disp.render.setAlignment(Align::TopLeft);
  disp.render.setCursor(x + 20, y + 7);
  disp.render.setFontColor(fg, bg);
  disp.render.setFontSize(17);

  if (isParentEntry) {
    disp.render.printf("../");
  } else if (workNode == fileTree.getRoot()) {  // ルート
    disp.render.printf("/");
  } else {
    printWithEllipsis(disp.render, workNode->name, x + 20, y + 7, width - 20 - 3, _dotsWidth);
  }
}

// クリック処理
void BrowserPanelRenderer::onClick(int index) {
  if (_browseDirNode == nullptr) return;

  if (hasParentEntry() && index == 0) {
    browserWindow.openParentDirectory();
    return;
  }

  Node* workNode = getNodeByDisplayIndex(index);
  if (workNode == nullptr) return;

  if (workNode->type == NODE_TYPE_DIR) {
    browserWindow.openDirectory(workNode);
    return;
  }

  ndFile.requestPlay(workNode);
}

void BrowserPanelRenderer::init() {
  disp.render.unloadFont();
  disp.render.setUseRenderTask(false);
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setAlignment(Align::TopLeft);
  disp.render.setFontSize(17);
  _dotsWidth = disp.render.getTextWidth("...");
}

////

void BrowserWindow::init() {
  // ヘッダーの初期化
  initHeaders();

  if (_sprFooter.width() == 0) {
    _sprFooter.createSprite(LCD_W, 23);
  }

  if (_sprCurrentDir.width() == 0) {
    _sprCurrentDir.setPsram(true);
    _sprCurrentDir.createSprite(LCD_W, CURRENTDIRHEIGHT);
  }

  _lastCurrentDirNode = nullptr;
  _browseDirNode = nullptr;
  _selectedNode = nullptr;
}

// ヘッダ部初期化
void BrowserWindow::initHeaders() {
  // スプライトが既に初期化されているかチェック
  if (_sprHeaderJP.width() > 0 && _sprHeaderEN.width() > 0) return;

  // 日本語ヘッダー作成
  _sprHeaderJP.setPsram(true);
  _sprHeaderJP.createSprite(LCD_W, 26);
  _sprHeaderJP.fillSprite(C_HEADER);

  disp.render.setDrawer(_sprHeaderJP);
  disp.render.setAlignment(Align::TopLeft);
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setFontSize(17);
  disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
  disp.render.setCursor(6, 4);
  disp.render.printf("ファイルブラウザ");
  disp.render.unloadFont();

  // 英語ヘッダー作成
  _sprHeaderEN.setPsram(true);
  _sprHeaderEN.createSprite(LCD_W, 26);
  _sprHeaderEN.fillSprite(C_HEADER);
  //_sprHeaderEN.pushImage(146, 3, CFG_ICON_WIDTH, CFG_ICON_HEIGHT,
  // browserIcon);

  disp.render.setDrawer(_sprHeaderEN);
  disp.render.setAlignment(Align::TopLeft);
  // disp.render.loadFont(nimbusBold, sizeof(nimbusBold));
  disp.render.loadFont(fontMain, sizeof(fontMain));
  disp.render.setFontSize(16);
  disp.render.setFontColor(C_LIGHTGRAY, C_HEADER);
  disp.render.setCursor(6, 4);
  disp.render.printf("File Browser");
  disp.render.unloadFont();
}

void BrowserWindow::draw() {
  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  frameBuffer.fillSprite(TFT_WHITE);

  // 事前作成したヘッダー部
  if (ndConfig.get(CFG_LANG) == LANG_JA) {
    _sprHeaderJP.pushSprite(&frameBuffer, 0, 0);
  } else {
    _sprHeaderEN.pushSprite(&frameBuffer, 0, 0);
  }

  // カレントディレクトリ部
  drawCurrentDir();

  // パネル部
  pnlFiles.setItemCount(_browseDirNode->fileCount + _browseDirNode->dirCount +
                        (browserRenderer.hasParentEntry() ? 1 : 0));

  // ブラウザ内の選択ノードを初期選択にする
  Node* selectedNode = _selectedNode;
  if (selectedNode == nullptr || selectedNode->parent != _browseDirNode) {
    selectedNode = (ndFile.currentNode && ndFile.currentNode->parent == _browseDirNode)
                       ? ndFile.currentNode
                       : nullptr;
  }

  Node* workNode = _browseDirNode->firstChild;
  pnlFiles.currentIndex = browserRenderer.hasParentEntry() ? 1 : 0;
  for (int n = 0; n < _browseDirNode->fileCount + _browseDirNode->dirCount; n++) {
    if (workNode == selectedNode) {
      pnlFiles.currentIndex = browserRenderer.hasParentEntry() ? n + 1 : n;
      break;
    }
    workNode = workNode->next;
  }

  pnlFiles.ensureVisible();
  pnlFiles.update(frameBuffer);

  // フッタ部
  drawFooter(true);

  //
  frameBuffer.pushSprite(0, 0);
  xSemaphoreGive(spFrameBuffer);  // 描画完了
}

void BrowserWindow::drawFooterStatic() {
  _sprFooter.fillSprite(TFT_WHITE);
  _sprFooter.fillRoundRect(4, 0, 52, 23, 2, C_FOOTER_ACTIVE);
  _sprFooter.fillRoundRect(124, 0, 42, 23, 2, C_FOOTER_ACTIVE);

  disp.render.setDrawer(_sprFooter);
  disp.render.setFontColor(C_LIGHTGRAY, C_FOOTER_ACTIVE);

  disp.render.setAlignment(Align::TopCenter);
  disp.render.setFontSize(17);
  disp.render.setCursor(4 + 52 / 2, 4);
  if (ndConfig.get(CFG_LANG) == LANG_JA) {
    disp.render.printf("閉じる");
  } else {
    disp.render.printf("Close");
  }
  disp.render.setCursor(124 + 42 / 2, 4);
  disp.render.printf("OK");

  disp.render.setAlignment(Align::TopLeft);
  disp.render.setFontSize(17);
}

void BrowserWindow::drawFooter(bool toFrameBuffer) {
  if (toFrameBuffer) {
    _sprFooter.pushSprite(&frameBuffer, 0, 293);
  } else {
    _sprFooter.pushSprite(&lcd, 0, 293);
  }

  drawFooterState(toFrameBuffer);
}

bool BrowserWindow::isFooterUpEnabled() const {
  Node* selectedNode = browserRenderer.getNodeByDisplayIndex(pnlFiles.currentIndex);
  return (browserRenderer.hasParentEntry() && pnlFiles.currentIndex == 0) ||
         (selectedNode != nullptr && selectedNode->parent != nullptr &&
          selectedNode->parent != fileTree.getRoot());
}

void BrowserWindow::drawFooterState(bool toFrameBuffer) {
  bool up = isFooterUpEnabled();

  if (toFrameBuffer) {
    frameBuffer.fillRoundRect(93, 293, 27, 23, 2, up ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
    if (up) {
      disp.render.setDrawer(frameBuffer);
      disp.render.setFontColor(C_LIGHTGRAY, C_FOOTER_ACTIVE);
      disp.render.setAlignment(Align::TopCenter);
      disp.render.setFontSize(17);
      disp.render.setCursor(93 + 27 / 2, 297);
      disp.render.printf("../");
      disp.render.setAlignment(Align::TopLeft);
      disp.render.setFontSize(17);
    }
  } else {
    lcd.fillRoundRect(93, 293, 27, 23, 2, up ? C_FOOTER_ACTIVE : C_FOOTER_INACTIVE);
    if (up) {
      disp.render.setDrawer(lcd);
      disp.render.setFontColor(C_LIGHTGRAY, C_FOOTER_ACTIVE);
      disp.render.setAlignment(Align::TopCenter);
      disp.render.setFontSize(17);
      disp.render.setCursor(93 + 27 / 2, 297);
      disp.render.printf("../");
      disp.render.setAlignment(Align::TopLeft);
      disp.render.setFontSize(17);
    }
  }
}

int BrowserWindow::getItemCount() const {
  // 親移動項目を含めた表示件数を返す
  if (_browseDirNode == nullptr) return 0;
  return _browseDirNode->fileCount + _browseDirNode->dirCount +
         (browserRenderer.hasParentEntry() ? 1 : 0);
}

void BrowserWindow::selectItem(int index) {
  // 表示インデックスを更新して一覧を再描画する
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  if (index < 0) index = 0;
  if (index >= itemCount) index = itemCount - 1;

  xSemaphoreTake(spFrameBuffer, portMAX_DELAY);
  pnlFiles.currentIndex = index;
  pnlFiles.ensureVisible();
  pnlFiles.update(frameBuffer);
  drawFooterState(true);
  frameBuffer.pushSprite(0, 0);
  xSemaphoreGive(spFrameBuffer);
}

void BrowserWindow::moveSelection(int delta) {
  // 先頭と末尾でループする選択移動を行う
  int itemCount = getItemCount();
  if (itemCount <= 0) return;

  int nextIndex = pnlFiles.currentIndex + delta;
  if (nextIndex < 0) {
    nextIndex = itemCount - 1;
  } else if (nextIndex >= itemCount) {
    nextIndex = 0;
  }

  selectItem(nextIndex);
}

void BrowserWindow::openDirectory(Node* dirNode, Node* selectedNode) {
  ScopedEncoderDisable encoderGuard;
  _browseDirNode = (dirNode != nullptr) ? dirNode : fileTree.getRoot();
  _selectedNode = selectedNode;
  browserRenderer.setBrowseDirNode(_browseDirNode);
  pnlFiles.resetScroll();
  draw();
}

bool BrowserWindow::openParentDirectory() {
  if (_browseDirNode == nullptr || _browseDirNode == fileTree.getRoot() ||
      _browseDirNode->parent == nullptr) {
    return false;
  }

  openDirectory(_browseDirNode->parent, _browseDirNode);
  return true;
}

void BrowserWindow::onCurrentNodeChanged(Node* prevNode, Node* currentNode) {
  // ブラウザ表示中に再生中項目とその親ディレクトリの灰色表示を更新する
  if (disp.currentView != ViewMode::Browser || _browseDirNode == nullptr) return;

  bool prevInBrowse = prevNode != nullptr && prevNode->parent == _browseDirNode;
  bool currentInBrowse = currentNode != nullptr && currentNode->parent == _browseDirNode;
  Node* prevParent = (prevNode != nullptr) ? prevNode->parent : nullptr;
  Node* currentParent = (currentNode != nullptr) ? currentNode->parent : nullptr;
  bool prevParentInBrowse = prevParent != nullptr && prevParent->parent == _browseDirNode;
  bool currentParentInBrowse = currentParent != nullptr && currentParent->parent == _browseDirNode;

  if (!prevInBrowse && !currentInBrowse && !prevParentInBrowse && !currentParentInBrowse) return;

  if (xSemaphoreTake(spFrameBuffer, 0) != pdTRUE) return;
  pnlFiles.invalidate();  // 全体再描画指示
  pnlFiles.update(frameBuffer);
  frameBuffer.pushSprite(0, 0);
  xSemaphoreGive(spFrameBuffer);
}

// カレントディレクトリ部をフレームバッファに描画します
void BrowserWindow::drawCurrentDir() {
  Node* currentDirNode = _browseDirNode;

  if (_lastCurrentDirNode != currentDirNode) {
    _sprCurrentDir.fillSprite(C_HIGHGRAY);
    _sprCurrentDir.pushImage(2, 5, 16, 16, icoFolderOpen);

    if (currentDirNode != nullptr) {
      disp.render.setDrawer(_sprCurrentDir);
      disp.render.setAlignment(Align::TopLeft);
      disp.render.setFontColor(C_DARK, C_HIGHGRAY);
      disp.render.setCursor(20, 7);
      if (currentDirNode == fileTree.getRoot()) {  // ルート
        disp.render.printf("/");
      } else {
        printWithEllipsis(disp.render, currentDirNode->name, 20, 6, LCD_W - 20);
      }
    }

    _lastCurrentDirNode = currentDirNode;
  }

  _sprCurrentDir.pushSprite(&frameBuffer, 0, 26);
}

void BrowserWindow::close() {
  visible = false;
}
void BrowserWindow::eventHandler(event ev) {
  switch (ev) {
    case event::Up: {
      moveSelection(-1);
      break;
    }
    case event::Down: {
      moveSelection(1);
      break;
    }
    case event::EncClick: {
      pnlFiles.clickCurrentItem();
      break;
    }
    case event::Right: {
      break;
    }
    case event::Menu: {
      this->show();
      break;
    }
    case event::Option: {
      break;
    }
    case event::UpDir: {
      openParentDirectory();
      break;
    }
    case event::Close: {
      this->close();
      if (disp.lastView == ViewMode::Visual) {
        visualWindow.show();
      } else {
        playerWindow.show();
      }
      break;
    }
  }
}

void BrowserWindow::show() {
  ScopedEncoderDisable encoderGuard;
  visible = true;
  disp.currentView = ViewMode::Browser;

  // 共有の描画先・ラベルへのアクセスを曲切り替え時の描画と直列化する。
  lockDrawing();
  browserRenderer.init();
  drawFooterStatic();
  unlockDrawing();

  openDirectory((ndFile.currentNode && ndFile.currentNode->parent != nullptr)
                    ? ndFile.currentNode->parent
                    : fileTree.getRoot(),
                ndFile.currentNode);
}

BrowserWindow browserWindow = BrowserWindow();
