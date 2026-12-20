#include "nd.h"

#include "SI5351.hpp"
#include "fm.h"
#include "keyinfo.h"
#include "okim6258.h"

// ND ステートの初期化
tMode ND::currentMode = MODE_PLAYER;
FileFormat ND::fileFormat = FileFormat::Unknown;
bool ND::canPlay = false;
bool ND::isPaused = false;

std::array<si5351Freq_t, 3> ND::freq = {SI5351_UNDEFINED, SI5351_UNDEFINED, SI5351_UNDEFINED};

byte ND::chipSlot[15];
byte ND::clockSlot[15];  // クロック使用番号

std::vector<String> ND::chipNames;

// openFile() で両チップをハードウェアリセットした後の共通初期値。
void ND::resetX68kSound() {
  KeyBoard.reset();
  okim6258.reset();
  okim6258.latchAdpcmConfig();
  FM.setOKIM6258divider(okim6258.state.divider);

  for (int ch = 0; ch < 8; ++ch) {
    FM.setRegisterOPM(0x38 + ch, 0, 0);  // 各チャンネルの変調感度
  }
  FM.setRegisterOPM(0x01, 0, 0);     // LFO リセット解除
  FM.setRegisterOPM(0x0f, 0, 0);     // ノイズ無効
  FM.setRegisterOPM(0x19, 0, 0);     // 振幅変調深度
  FM.setRegisterOPM(0x19, 0x80, 0);  // 位相変調深度
}

void ND::setX68kClocks() {
  freq[0] = SI5351_4000;
  freq[1] = SI5351_8000;
  chipNames = {formatChipName(freq[0], CHIP_YM2151), formatChipName(freq[1], CHIP_OKIM6258)};
  SI5351.setFreq(freq[0], 0);
  SI5351.setFreq(freq[1], 1);
  SI5351.enableOutputs(true);
}

// チップ名のフォーマット
String ND::formatChipName(si5351Freq_t freq, t_chip chip) {
  char buf[10];

  if (freq != SI5351_UNDEFINED) {
    const unsigned int rounded100Hz = (static_cast<unsigned int>(freq) + 50u) / 100u;
    snprintf(buf, sizeof(buf), "%u.%04u", rounded100Hz / 10000u, rounded100Hz % 10000u);
    buf[5] = '\0';  // 周波数表示は先頭5文字まで。
    return CHIP_LABEL[chip] + " @ " + buf + " MHz";
  }
  return CHIP_LABEL[chip];
}
