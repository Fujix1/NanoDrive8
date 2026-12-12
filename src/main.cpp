/**
 * Nano Drive Firmware
 * 2024 - 2026 (C) Fujix
 * e2j.net
 *
 * This software uses the following libraries:
 *
 *  Open Font Render
 *  URL: https://github.com/takkaO/OpenFontRender
 *  Author: takkaO
 *  License: FreeType License
 *  Portions of this software are copyright © The FreeTypeProject (www.freetype.org).
 *  All rights reserved.
 *
 *  LovyanGFX
 *  URL: https://github.com/lovyan03/LovyanGFX
 *  Author: lovyan03
 *  License: FreeBSD
 *
 *  PNGdec
 *  URL: https://github.com/bitbank2/PNGdec
 *  Author: Larry Bank
 *  License: Apache-2.0
 *
 *  Adafruit TCA8418
 *  URL: https://github.com/adafruit/Adafruit_TCA8418
 *  Author: Adafruit
 *  License: BSD-3-Clause
 *
 *  Adafruit AW9523
 *  URL: https://github.com/adafruit/Adafruit_AW9523
 *  Author: Adafruit
 *  License: BSD-3-Clause
 *
 *  Adafruit BusIO
 *  URL: https://github.com/adafruit/Adafruit_BusIO
 *  Author: Adafruit
 *  License: MIT
 *
 *  LZEXE
 *  URL: https://bellard.org/lzexe/
 *  Author: Fabrice Bellard
 *  License: MIT
 *
 *  BIZ UDPGothic
 *  URL:https://fonts.google.com/specimen/BIZ+UDPGothic/license
 *  License: SIL OPEN FONT LICENSE Version 1.1 - 26 February 2007
 *  Copyright 2022 The BIZ UDGothic Project Authors
 *  (https://github.com/googlefonts/morisawa-biz-ud-mincho) This Font Software is
 *  licensed under the SIL Open Font License, Version 1.1 . This license is
 *  copied below, and is also available with a FAQ at:
 *  https://openfontlicense.org
 *
 *  ZMD v2 playback references Z-MUSIC SYSTEM v2.08 (kg68k/zmusic2).
 *  Original Z-MUSIC SYSTEM
 *  Copyright (C) 1991, 1992, 1993, 1994 Zenji Nishikawa (ZENJI SOFT).
 *  URL: https://github.com/kg68k/zmusic2
 *
 */

#include <driver/gpio.h>
#include <esp_intr_alloc.h>

#include "config.h"
//--
#include "NJU72342.h"
#include "SI5351.hpp"
#include "common.h"
#include "disp.h"
#include "file.h"
#include "fm.h"
#include "input.h"
#include "leds.h"
#include "mdx.h"
#include "okim6258.h"
#include "otg.h"
#include "serialman.h"
#include "vgm.h"
#include "zmusic.h"

void setup() {
  disableCore0WDT();  // ウォッチドッグ0無効化
  digitalWrite(D0, HIGH);

  pinMode(D0, OUTPUT);
  pinMode(WR, OUTPUT);
  pinMode(CS0, OUTPUT);  // 起動時出力に設定必須
  pinMode(CS1, OUTPUT);
  pinMode(CS2, OUTPUT);
  pinMode(A0, OUTPUT);
  pinMode(A1, OUTPUT);

  // USB の初期化前に起動モードを決める。
  ndConfig.init();
  ndConfig.loadCfg();
  if (ND::currentMode != MODE_MIDI) {
    // HWCDC の起動後の resize は RX キューを削除するため、割り込み開始前に確保する。
    serialMan.beginUsb();
  }
  Serial.printf("Flash - %'d Bytes at %'d\n", ESP.getFlashChipSize(), ESP.getFlashChipSpeed());

  delay(200);
  Wire.begin(I2C_SDA, I2C_SCL, I2C_CLOCK);

  const bool psramReady = psramInit();
  // ディスプレイ初期化
  if (!disp.init()) {
    Serial.println("disp.init() failed.");
    vTaskSuspend(nullptr);
    return;
  }

  lcd.setFont(&fonts::Font2);
  lcd.println("NANO DRIVE 8");
  lcd.println("2024 -2027 Fujix@e2j.net");
  lcd.printf("Firmware ver %s\n", ND_FIRMWARE_VERSION);
  if (ND::currentMode == MODE_MIDI) {
    lcd.println("OTG MIDI mode.");
  }
  lcd.printf("\n");

  delay(300);  // 安定用必須

  // PSRAM 初期化確認
  if (psramReady) {
    lcd.printf("PSRAM initialized.\n");
  } else {
    lcd.printf("[ERROR] PSRAM not available.\n");
    exit;
  }

  delay(300);  // 安定用必須

  const tLastView savedLastView = ndConfig.loadLastView();

  // The GPIO service is shared by OKI and input pins. Serial audio reads
  // internal RAM only: keep its requests serviced while NVS writes disable
  // the flash cache. Player audio still reads PSRAM, so retain its existing
  // non-IRAM allocation. Choose after loading the mode, before adding input.
  const int gpioIsrFlags =
      ESP_INTR_FLAG_LEVEL3 | (ND::currentMode == MODE_SERIAL ? ESP_INTR_FLAG_IRAM : 0);
  ESP_ERROR_CHECK(gpio_install_isr_service(gpioIsrFlags));

  // ﾆｭｳﾘｮｸ
  if (input.init()) {
    lcd.printf("Input initialized.\n");
  } else {
    lcd.printf("[ERROR] Input IC TCA8418 failed.\n");
  }
  delay(100);

  // NJU72342 初期化
  nju72342.init(I2C_SDA, I2C_SCL, I2C_CLOCK, ndConfig.get(CFG_FADEOUT), true);
  ndConfig.applyCfg();

  // SI5351 初期化
  SI5351.begin(I2C_SDA, I2C_SCL, I2C_CLOCK);
  SI5351.setFreq(SI5351_4000, 0);
  SI5351.setFreq(SI5351_4000, 1);
  SI5351.enableOutputs(true);

  // VGM用GPIO初期化
  // Lovyanの初期化で上書きされるので、initDisp();の後に呼び出す
  FM.begin();

  // プレーヤーとシリアルで使用する鍵盤・メーター画像を、受信開始前に初期化する。
  visualWindow.init();

  // シリアルモードでは SD や再生用タスクを初期化せず、設定画面と入力を有効にする。
  if (ND::currentMode == MODE_SERIAL) {
    if (Leds.init()) {
      Leds.startupTest();
      Leds.setAll(0);
      // Leds.set(8, 3);
      // Leds.set(9, 3);
      // Leds.set(10, 3);
      FM.refreshChannelMaskLeds();
    }
    cfgWindow.init();
    serialMan.init();
    serialMan.startSerialTask();
    input.setEnabled(true);
    return;
  }

  FM.reset();

  // SD初期化
  if (!ndFile.init()) {
    ESP.restart();
  }
  if (ND::currentMode == MODE_MIDI) otg_start(ndFile.data, MAX_MDX_SIZE);

  Serial.printf("Flash - %'d Bytes at %'d\n", ESP.getFlashChipSize(), ESP.getFlashChipSpeed());
  //

  if (!fileTree.begin("/")) {
    lcd.println("[ERROR] Not enough memory to scan SD.");
    Serial.println("[ERROR] Not enough memory to scan SD.");
    vTaskSuspend(nullptr);
  }

  if (Leds.init()) {
    Leds.startupTest();
    Leds.setAll(0);
    Leds.set(8, 3);
    Leds.set(9, 3);
    Leds.set(10, 3);
    FM.refreshChannelMaskLeds();
  }

  MDX.init();

  // OKIM6258割り込み初期化
  okim6258.init();

  vgm.init();
  cfgWindow.init();
  browserWindow.init();

  // 入力有効化
  input.setEnabled(true);

  ndFile.restoreSelection();

  if (!ndFile.currentNode) {
    if (ND::currentMode == MODE_MIDI) {
      playerWindow.dispData.type = "--";
      playerWindow.show();
      return;
    }
    lcd.printf("[ERROR] No playable file.\n");
    exit;
  }

  if (savedLastView == LAST_VIEW_VISUAL) {
    disp.currentView = ViewMode::Visual;
    disp.lastView = ViewMode::Visual;
  } else {
    disp.currentView = ViewMode::Player;
    disp.lastView = ViewMode::Player;
  }

  ndFile.openFile(fileTree.getFullPath(ndFile.currentNode));

  if (savedLastView == LAST_VIEW_VISUAL) {
    visualWindow.show();
  } else {
    playerWindow.show();
  }

  vgm.startTick = micros64();
}

static void processSmf() {
  static bool handledEnd = false;
  const auto status = MIDI.status();
  if (!status.outputReady && ND::isPaused) {
    cancelPlayHoldCountdown();
    ND::isPaused = false;
  }
  if (status.playback != OTG_PLAYBACK_DONE) {
    handledEnd = false;
    return;
  }
  if (handledEnd || !status.outputReady) return;
  handledEnd = true;
  switch (ndConfig.get(CFG_REPEAT)) {
    case REPEAT_ONE:
      ndFile.filePlay(0);
      break;
    case REPEAT_FOLDER:
      ndFile.filePlay(1);
      break;
    case REPEAT_ALL:
      if (fileTree.getNextFileNode(ndFile.currentNode, false)) {
        ndFile.filePlay(1);
      } else {
        ndFile.dirPlay(1);
      }
      break;
  }
}

void loop() {
  if (ND::currentMode == MODE_SERIAL) {
    while (1) {
      input.inputHandler();
      vTaskDelay(1);
    }
  }

  while (1) {
    FM.applyPendingChannelMask();

    if ((ND::fileFormat == FileFormat::VGM || ND::fileFormat == FileFormat::VGZ) && ND::canPlay &&
        !ND::isPaused) {
      vgm.vgmProcess();
    }
#ifdef USE_MDX
    else if (ND::fileFormat == FileFormat::MDX && ND::canPlay && !ND::isPaused) {
      MDX.process();
    }
#endif
    else if ((ND::fileFormat == FileFormat::ZMD2 || ND::fileFormat == FileFormat::ZMS2) &&
             ND::canPlay) {
      monitorZMusicMidi();
      if (ND::canPlay && !ND::isPaused) processZMusic();
    } else if (ND::fileFormat == FileFormat::SMF) {
      processSmf();
    }
    ndFile.processPendingPlayRequest();
    input.inputHandler();
    if (ND::currentMode == MODE_MIDI && (!ND::canPlay || ND::isPaused)) vTaskDelay(1);
  }
}
