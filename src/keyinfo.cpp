#include "keyinfo.h"

keyboard::keyboard() {
  // セマフォ
  keyinfoMutex = xSemaphoreCreateMutex();
  for (int i = 0; i < DEVICE_COUNT; i++) {
    for (int j = 0; j < MAX_CHANNELS; j++) {
      keyInfo[i][j] = (struct NoteInfo){0, 0};
    }
  }
  for (int i = 0; i < 16; i++) {
    trackPan[i] = (i < 8) ? PAN_CENTER : PAN_MUTE;
    trackKeyOn[i] = false;
    trackLevel[i] = 0;
    trackTone[i] = 0xff;
  }
}

void keyboard::reset() {
  if (xSemaphoreTake(keyinfoMutex, portMAX_DELAY) == pdTRUE) {
    for (int i = 0; i < DEVICE_COUNT; i++) {
      for (int j = 0; j < device_channels[i]; j++) {
        keyInfo[i][j] = (struct NoteInfo){0, 0};
      }
    }
    for (int i = 0; i < 16; i++) {
      trackPan[i] = (i < 8) ? PAN_CENTER : PAN_MUTE;
      trackKeyOn[i] = false;
      trackLevel[i] = 0;
      trackTone[i] = 0xff;
    }
    xSemaphoreGive(keyinfoMutex);
    // Serial.printf("Key Info Reset.\n");
  }
}

void keyboard::set(t_device device, u8_t ch, NoteInfo ni) {
  if (xSemaphoreTake(keyinfoMutex, portMAX_DELAY) == pdTRUE) {
    keyInfo[device][ch] = (struct NoteInfo)ni;
    xSemaphoreGive(keyinfoMutex);
  }
}

u8_t ym2151VisualLevel(uint32_t pitch, uint32_t totalLevels) {
  static constexpr u8_t carriers[] = {0x08, 0x08, 0x08, 0x08, 0x0c, 0x0e, 0x0e, 0x0f};
  const u8_t activeCarriers = (pitch >> 16) & carriers[(pitch >> 24) & 7];
  u8_t minTl = 127;
  for (int op = 0; op < 4; ++op) {
    if (activeCarriers & (1 << op)) {
      const u8_t tl = (totalLevels >> (8 * op)) & 127;
      if (tl < minTl) minTl = tl;
    }
  }
  return (127 - minTl) >> 3;
}

void setKeyboardYM2151ChannelMask(u8_t mask) {
  if (xSemaphoreTake(KeyBoard.keyinfoMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    KeyBoard.ym2151ChannelMask = mask;
    xSemaphoreGive(KeyBoard.keyinfoMutex);
  }
}

keyboard KeyBoard = keyboard();
