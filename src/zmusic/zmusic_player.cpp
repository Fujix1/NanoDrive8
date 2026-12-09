#include "zmusic.h"

#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <memory>

#include "file.h"
#include "keyinfo.h"
#include "leds.h"
#include "okim6258.h"
#include "sjis.h"
#include "unlz.h"

namespace {
uint64_t firstTick;
uint64_t nextTick;
std::atomic<uint32_t> elapsedSeconds{0};
std::atomic<uint32_t> tempoBpm{0};
void* workspace;
struct ZpdCache {
  ZMusicPcmSample samples[ZMUSIC_ZPD_SAMPLES];
  uint32_t decodedOffsets[ZMUSIC_ZPD_SAMPLES];
  uint32_t sourceSize;
  uint32_t decodedSize;
  bool hlzd;
};
constexpr uint32_t kNotDecoded = UINT32_MAX;
ZpdCache* zpdCache;
String cachedZpdPath;
size_t cachedZpdSize;
time_t cachedZpdDate;
tPan pcmPan = PAN_CENTER;

bool allocatePcmCache() {
  if (!zpdCache) {
    zpdCache = static_cast<ZpdCache*>(
        heap_caps_malloc(sizeof(ZpdCache), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  return zpdCache != nullptr;
}

void resetPcmCache() {
  invalidateZMusicPcmCache();
  for (auto& sample : zpdCache->samples) sample = {};
  for (uint32_t& offset : zpdCache->decodedOffsets) offset = kNotDecoded;
  zpdCache->sourceSize = 0;
  zpdCache->decodedSize = 0;
  zpdCache->hlzd = false;
}

bool loadZpd(const String& path) {
  File file = SD.open(path);
  if (!file || file.isDirectory()) return false;
  const size_t size = file.size();
  const time_t date = file.getLastWrite();
  if (size < 10 || size > MAX_ZPD_SIZE) return false;
  if (cachedZpdPath.equalsIgnoreCase(path) && cachedZpdSize == size && cachedZpdDate == date) {
    Serial.printf("ZPD cache hit: %s\n", path.c_str());
    return true;
  }

  if (!allocatePcmCache()) return false;
  resetPcmCache();
  uint8_t* data = ndFile.data + ZPD_OFFSET;
  if (file.read(data, size) != size) return false;
  size_t zpdSize = size;
  const bool hlzd = unlz::hasHlzdHeader(data, size);
  if (hlzd) {
    const size_t expandedSize = unlz::hlzdSize(data, size);
    if (!expandedSize || expandedSize > MAX_ZPD_SIZE) return false;
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> compressed(
        static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        heap_caps_free);
    if (!compressed) return false;
    memcpy(compressed.get(), data, size);
    const auto result = unlz::decodeHlzd(compressed.get(), size, data, MAX_ZPD_SIZE);
    if (result.result != unlz::Result::Ok) return false;
    zpdSize = result.bytesWritten;
  }
  if (!zmusic_read_zpd(data, zpdSize, zpdCache->samples)) return false;
  zpdCache->sourceSize = zpdSize;
  zpdCache->hlzd = hlzd;
  cachedZpdPath = path;
  cachedZpdSize = size;
  cachedZpdDate = date;
  return true;
}

bool loadPcmFile(const String& path, unsigned key) {
  File file = SD.open(path);
  if (!file || file.isDirectory()) return false;
  const size_t size = file.size();
  const uint32_t offset = zpdCache->sourceSize;
  if (!size || size > MAX_ZPD_SIZE - offset) return false;
  if (file.read(ndFile.data + ZPD_OFFSET + offset, size) != size) return false;
  // 追加ファイルで変更したサンプルテーブルを、別の曲で ZPD のキャッシュとして使わない。
  invalidateZMusicPcmCache();
  zpdCache->samples[key] = {offset, static_cast<uint32_t>(size)};
  zpdCache->decodedOffsets[key] = kNotDecoded;
  zpdCache->sourceSize += size;
  return true;
}

String pcmFilename(const uint8_t* reference, size_t length) {
  String name = sjisToUtf8(std::vector<uint8_t>(reference, reference + length));
  name.replace('\\', '/');
  return name;
}

String pcmPath(const String& folder, const String& name) {
  return name.startsWith("/") ? name : folder + (folder == "/" ? "" : "/") + name;
}

bool decodeAdpcmSamples() {
  bool needed[ZMUSIC_ZPD_SAMPLES];
  zmusic_plan_adpcm(needed);
  const uint32_t start = micros();
  const uint32_t initialSize = zpdCache->decodedSize;
  for (unsigned i = 0; i < ZMUSIC_ZPD_SAMPLES; ++i) {
    const auto& sample = zpdCache->samples[i];
    uint32_t& offset = zpdCache->decodedOffsets[i];
    if (!needed[i] || !sample.size || offset != kNotDecoded) continue;
    // 別キーから同じデータを参照している場合は、展開先も共有する。
    for (unsigned j = 0; j < ZMUSIC_ZPD_SAMPLES; ++j) {
      const auto& other = zpdCache->samples[j];
      if (sample.offset == other.offset && sample.size == other.size &&
          zpdCache->decodedOffsets[j] != kNotDecoded) {
        offset = zpdCache->decodedOffsets[j];
        break;
      }
    }
    if (offset == kNotDecoded) {
      if (sample.size > (MAX_PCM_SIZE - zpdCache->decodedSize) / 4u) return false;
      offset = zpdCache->decodedSize;
      okim6258.decodeSample(sample.offset, sample.size, offset);
      zpdCache->decodedSize += sample.size * 4u;
    }
  }
  if (zpdCache->decodedSize != initialSize) {
    Serial.printf("Z-MUSIC ADPCM decoded: %u bytes in %u us\n",
                  static_cast<unsigned>(zpdCache->decodedSize - initialSize),
                  static_cast<unsigned>(micros() - start));
  }
  return true;
}

bool outputPcm(uint8_t channel, int sampleId, uint8_t mode, uint8_t volume, uint8_t pan) {
  auto& state = okim6258.state;
  const bool play = sampleId >= 0;
  ZMusicPcmSample sample{};
  Pcm8Mode format{};
  if (play) {
    if (mode >= sizeof(PCM8_MODES) / sizeof(PCM8_MODES[0])) return false;
    sample = zpdCache->samples[sampleId];
    format = PCM8_MODES[mode];
    if (!sample.size || (format.dataKind == 5 && (sample.size & 1))) return false;
    if (format.dataKind == 4) {
      const uint32_t decoded = zpdCache->decodedOffsets[sampleId];
      if (decoded == kNotDecoded) return false;
      // 共通ミキサーは展開済みADPCMの開始位置をソースバイト単位で受け取る。
      sample.offset = decoded / 4u;
    }
  }
  static const tPan pans[] = {PAN_MUTE, PAN_LEFT, PAN_RIGHT, PAN_CENTER};
  const tPan panValue = play ? pans[pan] : PAN_MUTE;
  if (play && panValue != PAN_MUTE && pcmPan != panValue) {
    nju72342.panSetPan(panValue);
    pcmPan = panValue;
  }
  portENTER_CRITICAL(&okim6258Mux);
  ++state.playSerial[channel];
  state.currentBlockId[channel] = sampleId;
  state.posInBlock[channel] = 0;
  state.blockStartPos[channel] = sample.offset;
  state.blockSizeBytes[channel] = sample.size;
  state.pcmDataKind[channel] = format.dataKind;
  state.zmusicRateStep[channel] = format.rateStep;
  state.zmusicRateCounter[channel] = 0;
  state.adpcmBlockVolume[channel] = play && panValue != PAN_MUTE ? PCM8_GAINS[volume] : 0;
  state.hold[channel] = false;
  portEXIT_CRITICAL(&okim6258Mux);

  if (xSemaphoreTake(KeyBoard.keyinfoMutex, portMAX_DELAY) == pdTRUE) {
    if (play) KeyBoard.trackTone[channel + 8] = sampleId <= 96 ? sampleId : 0xff;
    KeyBoard.trackPan[channel + 8] = panValue;
    if (play && panValue != PAN_MUTE && volume > KeyBoard.trackLevel[channel + 8]) {
      KeyBoard.trackLevel[channel + 8] = volume;
    }
    xSemaphoreGive(KeyBoard.keyinfoMutex);
  }
  return play;
}

void setPcmVolume(uint8_t channel, uint8_t volume) {
  auto& state = okim6258.state;
  portENTER_CRITICAL(&okim6258Mux);
  // ミュート中のサンプルは音量だけを変更しても鳴らさない。
  const bool audible = state.currentBlockId[channel] >= 0 && state.adpcmBlockVolume[channel] != 0;
  if (audible) state.adpcmBlockVolume[channel] = PCM8_GAINS[volume];
  portEXIT_CRITICAL(&okim6258Mux);

  if (audible && xSemaphoreTake(KeyBoard.keyinfoMutex, portMAX_DELAY) == pdTRUE) {
    if (volume > KeyBoard.trackLevel[channel + 8]) KeyBoard.trackLevel[channel + 8] = volume;
    xSemaphoreGive(KeyBoard.keyinfoMutex);
  }
}

bool isPcmPlaying(uint8_t channel) {
  portENTER_CRITICAL(&okim6258Mux);
  const bool playing = okim6258.state.currentBlockId[channel] >= 0;
  portEXIT_CRITICAL(&okim6258Mux);
  return playing;
}

void writeOpm(uint8_t reg, uint8_t value) {
  FM.setRegisterOPM(reg, value, 0);

  const bool keyOn = reg == 0x08 && (value & 0x78);
  const bool levelChange = (reg >= 0x20 && reg <= 0x27) || (reg >= 0x60 && reg <= 0x7f);
  if (!keyOn && !levelChange) return;

  const uint8_t ch = (keyOn ? value : reg) & 7;
  const uint32_t pitch = FM.visualPitch[ch].load(std::memory_order_relaxed);
  const uint32_t totalLevels = FM.visualTl[ch].load(std::memory_order_relaxed);
  const u8_t level = ym2151VisualLevel(pitch, totalLevels);
  // 描画周期より短い発音も拾えるよう、次の描画までピークを保持する。
  if (level && xSemaphoreTake(KeyBoard.keyinfoMutex, portMAX_DELAY) == pdTRUE) {
    if (level > KeyBoard.trackLevel[ch]) KeyBoard.trackLevel[ch] = level;
    xSemaphoreGive(KeyBoard.keyinfoMutex);
  }
}

void showNote(uint8_t channel, int note) {
  KeyBoard.set(YM2151, channel, note < 12 ? NoteInfo{0, 0} : NoteInfo{note / 12 - 1, note % 12});
}

void finishSong() {
  zmusic_stop();
  ND::canPlay = false;
  Leds.resetBeat();
  if (okim6258.state.zmusicPcmActive) nju72342.panMute();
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
}  // namespace

ZMusicLoadResult prepareZMusic(const uint8_t* data, size_t size) {
  firstTick = nextTick = 0;
  elapsedSeconds.store(0, std::memory_order_relaxed);
  pcmPan = PAN_CENTER;
  const size_t workspaceSize = zmusic_workspace_size();
  if (!workspace) workspace = heap_caps_malloc(workspaceSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const ZMusicLoadResult result = zmusic_load(data, size, {writeOpm, showNote}, workspace, workspaceSize);
  tempoBpm.store(result == ZMUSIC_INVALID ? 0 : zmusic_tempo_bpm(), std::memory_order_relaxed);
  return result;
}

void invalidateZMusicPcmCache() {
  cachedZpdPath = "";
  cachedZpdSize = 0;
}

String prepareZMusicPcm(const String& folder, bool& playable, bool& hlzd) {
  size_t length;
  const uint8_t* reference = zmusic_zpd_name(&length);
  String label;
  bool hasData = false;
  hlzd = false;
  if (reference) {
    label = pcmFilename(reference, length);
    if (label.lastIndexOf('.') <= label.lastIndexOf('/')) label += ".ZPD";
    const String path = pcmPath(folder, label);
    hasData = loadZpd(path);
    hlzd = hasData && zpdCache->hlzd;
    if (!hasData) {
      Serial.printf("ZPD: cannot load %s\n", path.c_str());
      label += " (missing)";
    }
  }

  bool cacheReady = hasData;
  for (unsigned key = 0; key < ZMUSIC_ZPD_SAMPLES; ++key) {
    const uint8_t* file = zmusic_sample_file(key);
    if (!file) continue;
    // 共通コマンドで後から読み込んだ ZPD に同じキーがあれば、そちらを使う。
    if (reference && file < reference && cacheReady && zpdCache->samples[key].size) continue;
    const String name = pcmFilename(file, std::strlen(reinterpret_cast<const char*>(file)));
    const String path = pcmPath(folder, name);
    if (!cacheReady && allocatePcmCache()) {
      resetPcmCache();
      cacheReady = true;
    }
    const bool loaded = cacheReady && loadPcmFile(path, key);
    if (!loaded) Serial.printf("Z-MUSIC PCM: cannot load %s\n", path.c_str());
    if (label.isEmpty()) label = loaded ? name : name + " (missing)";
    hasData |= loaded;
  }
  if (!hasData) return label;
  if (!decodeAdpcmSamples()) {
    Serial.printf("Z-MUSIC: decoded PCM exceeds capacity for %s\n", label.c_str());
    return label + " (too large)";
  }
  const bool hasPcmTrack = zmusic_enable_pcm(outputPcm, setPcmVolume, isPcmPlaying);
  playable = playable || hasPcmTrack;
  okim6258.state.zmusicPcmActive = playable;
  return label;
}

void warmupZMusicPcm() {
  if (!okim6258.state.zmusicPcmActive) return;
  okim6258.state.zmusicPcmWarmup = true;
  FM.setOKIM6258command(0b00000010, 1);
  delayMicroseconds(16000);
  nju72342.panUnmute();
  okim6258.state.zmusicPcmWarmup = false;
}

uint32_t zmusicElapsedSeconds() {
  return elapsedSeconds.load(std::memory_order_relaxed);
}

uint16_t zmusicTempoBpm() {
  return tempoBpm.load(std::memory_order_relaxed);
}

void processZMusic() {
  if (nju72342.fadeOutStatus == FADEOUT_COMPLETED) {
    finishSong();
    return;
  }

  const uint64_t now = micros64();
  if (nextTick == 0) firstTick = nextTick = now;
  if (now < nextTick) return;

  Leds.tickBeat(zmusic_whole_note_ticks(), zmusic_interval_us());
  if (!zmusic_tick()) {
    size_t offset;
    uint8_t command;
    if (zmusic_command_error(&offset, &command)) {
      ND::canPlay = false;
      Leds.resetBeat();
      if (okim6258.state.zmusicPcmActive) nju72342.panMute();
      Serial.printf("ZMD2: unsupported or invalid command %02X at offset %u\n", command,
                    static_cast<unsigned>(offset));
    } else {
      finishSong();
    }
    return;
  }

  elapsedSeconds.store((now - firstTick) / 1000000, std::memory_order_relaxed);
  tempoBpm.store(zmusic_tempo_bpm(), std::memory_order_relaxed);
  const uint32_t interval = zmusic_interval_us();
  nextTick += interval;
  if (now >= nextTick) {
    nextTick += ((now - nextTick) / interval + 1) * interval;
  }
  if (nju72342.fadeOutStatus == FADEOUT_BEFORE &&
      zmusic_reached_loop_count(ndConfig.get(CFG_NUM_LOOP))) {
    nju72342.startFadeout();
  }
}
