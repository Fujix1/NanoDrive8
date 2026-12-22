#include "zmusic.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <esp_heap_caps.h>
#include <memory>

#include "file.h"
#include "input.h"
#include "keyinfo.h"
#include "leds.h"
#include "okim6258.h"
#include "otg.h"
#include "sjis.h"
#include "unlz.h"

namespace {
uint64_t firstTick;
uint64_t nextTick;
std::atomic<uint32_t> elapsedSeconds{0};
std::atomic<uint32_t> tempoBpm{0};
void* workspace;
bool neiroLoaded;
String midiFolder;
uint32_t midiConnection;
bool watchMidiConnection;
bool midiStreaming;
bool midiSetupPending;
uint64_t midiSetupReadyUs;
bool midiEnding;
bool midiWriteFailed;
std::atomic<bool> midiInterrupted{false};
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
String cachedListPath;
String cachedListFolder;
size_t cachedListSize;
time_t cachedListDate;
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

// Z-MUSIC v2 のサンプル加工用コーデック。演奏時の OKI コーデックとは累算方法が異なる。
struct SampleCodec {
  static constexpr int scale[] = {16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
                                  73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253,
                                  279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876,
                                  963, 1060, 1166, 1282, 1411, 1552};
  int16_t signal = 0;
  int index = 0;

  int16_t decode(unsigned nibble) {
    static constexpr int change[] = {-1, -1, -1, -1, 2, 4, 6, 8};
    const int step = scale[index];
    int delta = step / 8;
    if (nibble & 4) delta += step;
    if (nibble & 2) delta += step / 2;
    if (nibble & 1) delta += step / 4;
    signal = static_cast<int16_t>(signal + (nibble & 8 ? -delta : delta));
    index = std::max(0, std::min(48, index + change[nibble & 7]));
    return signal;
  }

  unsigned encode(int16_t value) {
    int diff = static_cast<int16_t>(value - signal);
    unsigned nibble = 0;
    if (diff < 0) {
      nibble = 8;
      diff = static_cast<int16_t>(-diff);
    }
    int step = scale[index];
    for (unsigned bit = 4; bit; bit >>= 1, step >>= 1) {
      if (diff > step) {
        diff -= step;
        nibble |= bit;
      }
    }
    decode(nibble);
    return nibble;
  }
};
constexpr int SampleCodec::scale[];

bool processSample(const ZMusicSampleDefinition& definition, ZMusicPcmSample sample,
                   ZMusicPcmSample mix, bool pcm16, uint32_t outputOffset) {
  static constexpr uint16_t pitchUp[] = {61858, 58386, 55109, 52016, 49097, 46341,
                                         43740, 41285, 38968, 36781, 34716, 32768};
  static constexpr uint16_t pitchDown[] = {0, 58179, 51236, 44682, 38496, 32657,
                                           27146, 21944, 17034, 12400, 8026, 3897};
  const unsigned pitch = definition.volume ? definition.pitch : 12;
  const unsigned gain = (definition.volume ? definition.volume : 100) * 128u / 100u;
  const unsigned inputCount = pcm16 ? sample.size / 2 : sample.size * 2;
  const unsigned mixCount = mix.size ? 2u * (definition.mix_delay + mix.size) : 0;
  const unsigned capacity = std::max(inputCount * (pitch < 12 ? 2u : 1u), mixCount);
  if (!inputCount || (pcm16 && (sample.size & 1)) || capacity > MAX_PCM_SIZE / sizeof(int16_t))
    return false;
  std::unique_ptr<int16_t, decltype(&heap_caps_free)> pcm(
      static_cast<int16_t*>(heap_caps_malloc(capacity * sizeof(int16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
      heap_caps_free);
  if (!pcm) return false;
  uint8_t* const data = ndFile.data + ZPD_OFFSET;
  const uint8_t* source = data + sample.offset;
  SampleCodec codec;
  unsigned count = 0;
  uint16_t phase = 0;
  int16_t previous = 0;
  for (unsigned i = 0; i < inputCount; ++i) {
    const int16_t sampleValue = pcm16
        ? static_cast<int16_t>((source[2 * i] << 8) | source[2 * i + 1])
        : codec.decode((source[i / 2] >> (4 * (i & 1))) & 15);
    const int16_t value = static_cast<int16_t>((sampleValue * static_cast<int>(gain)) >> 7);
    if (i && pitch > 12) {
      const unsigned next = phase + pitchUp[pitch - 13];
      phase = next;
      if (next >= 65536) pcm.get()[count++] = value;
    } else {
      if (i && pitch < 12) {
        const unsigned next = phase + pitchDown[pitch];
        phase = next;
        if (!pitch || next >= 65536)
          pcm.get()[count++] = static_cast<int16_t>(value + previous) >> 1;
      }
      pcm.get()[count++] = value;
    }
    previous = value;
  }
  const unsigned cut = 2u * definition.cut_offset;
  if (cut >= count) return false;
  int16_t* samples = pcm.get();
  if (definition.cut_size || cut) {
    const unsigned length = definition.cut_size ? 2u * definition.cut_size : count - cut;
    if (length > count - cut) return false;
    std::memmove(samples, samples + cut, length * sizeof(*samples));
    count = length;
  }
  if (definition.reverse) std::reverse(samples, samples + count);
  if (definition.fade_mode) {
    const unsigned pivot = 2u * definition.fade_offset;
    if (pivot >= count) return false;
    const bool fadeIn = definition.fade_mode & 0x80;
    const unsigned start = fadeIn ? 0 : pivot;
    const unsigned end = fadeIn ? pivot : count;
    const unsigned length = end - start;
    int level = fadeIn ? definition.fade_level : 128;
    const int direction = fadeIn ? 1 : -1;
    if (!length) return false;
    const unsigned range = 128u - definition.fade_level;
    const int step = static_cast<int>(range / length) * direction;
    const unsigned fraction = ((range % length) * 65536u + length - 1) / length;
    uint16_t remainder = 0;
    for (unsigned i = start; i < end; ++i) {
      samples[i] = (samples[i] * level) >> 7;
      const unsigned next = remainder + fraction;
      remainder = next;
      level += step + (next >= 65536 ? direction : 0);
    }
  }
  if (mixCount) {
    SampleCodec mixCodec;
    const unsigned start = 2u * definition.mix_delay;
    std::fill(samples + count, samples + std::max(count, mixCount), 0);
    for (unsigned i = start; i < mixCount; ++i) {
      const unsigned offset = i - start;
      const uint8_t pair = data[mix.offset + offset / 2];
      samples[i] = static_cast<int16_t>(samples[i] + mixCodec.decode((pair >> (4 * (offset & 1))) & 15));
    }
    count = std::max(count, mixCount);
  }
  const unsigned bytes = count / 2;
  if (!bytes || bytes > MAX_ZPD_SIZE - outputOffset) return false;
  codec = {};
  for (unsigned i = 0; i < bytes; ++i) {
    const unsigned low = codec.encode(samples[2 * i]);
    data[outputOffset + i] = low | (codec.encode(samples[2 * i + 1]) << 4);
  }
  zpdCache->samples[definition.key] = {outputOffset, bytes};
  zpdCache->decodedOffsets[definition.key] = kNotDecoded;
  zpdCache->sourceSize = outputOffset + bytes;
  invalidateZMusicPcmCache();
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

// SION2 starts Z-MUSIC with -sneiro.zms before loading individual songs.
using VoiceBuffer = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;
struct VoiceBank {
  VoiceBuffer data{nullptr, heap_caps_free};
  String path;
  size_t sourceSize = 0;
  time_t date = 0;
  size_t size = 0;
};

const VoiceBank* loadNeiro(const String& folder) {
  static VoiceBank cache;
  const String path = pcmPath(folder, "NEIRO.ZMS");
  if (!SD.exists(path)) {
    cache = VoiceBank{};
    return nullptr;
  }
  File file = SD.open(path);
  if (!file || file.isDirectory()) return nullptr;
  const size_t size = file.size();
  const time_t date = file.getLastWrite();
  if (cache.data && cache.path == path && cache.sourceSize == size && cache.date == date)
    return &cache;
  cache = VoiceBank{};
  if (!size || size > MAX_ZMD_SIZE) return nullptr;
  constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  VoiceBuffer source(static_cast<uint8_t*>(heap_caps_malloc(size, caps)), heap_caps_free);
  if (!source || file.read(source.get(), size) != size) return nullptr;
  file.close();
  unsigned line;
  const char* error;
  const size_t capacity = compileZms(source.get(), size, nullptr, MAX_ZMD_SIZE, line, error);
  if (capacity) {
    cache.data.reset(static_cast<uint8_t*>(heap_caps_malloc(capacity, caps)));
    if (!cache.data) return nullptr;
    cache.size = compileZms(source.get(), size, cache.data.get(), capacity, line, error);
  }
  if (!cache.size) {
    Serial.printf("Z-MUSIC: %s:%u: %s\n", path.c_str(), line, error);
    cache = VoiceBank{};
    return nullptr;
  }
  cache.path = path;
  cache.sourceSize = size;
  cache.date = date;
  return &cache;
}

String findPcmList(const String& folder, const String& base, const char* firstExtension,
                   const char* secondExtension) {
  for (const char* extension : {firstExtension, secondExtension}) {
    const String name = base + extension;
    if (SD.exists(pcmPath(folder, name))) return name;
  }
  return {};
}

bool applySampleDefinition(const ZMusicSampleDefinition& definition, const String& folder,
                           const String& name) {
  const unsigned key = definition.key;
  const ZMusicPcmSample old = zpdCache->samples[key];
  const uint32_t oldDecoded = zpdCache->decodedOffsets[key];
  const uint32_t outputOffset = zpdCache->sourceSize;
  const bool mixing = definition.mix_key != 0xffff;
  const ZMusicPcmSample mix = mixing ? zpdCache->samples[definition.mix_key] : ZMusicPcmSample{};
  const bool file = definition.filename != nullptr;
  const bool available = file ? loadPcmFile(pcmPath(folder, name), key)
                              : zpdCache->samples[definition.source_key].size != 0;
  if (!available) return false;
  const ZMusicPcmSample sample = zpdCache->samples[file ? key : definition.source_key];
  if (definition.volume || mixing || definition.cut_offset || definition.cut_size ||
      definition.reverse || definition.fade_mode) {
    const bool pcm16 = file && name.length() >= 4 &&
                       name.substring(name.length() - 4).equalsIgnoreCase(".P16");
    if ((!mixing || mix.size) && processSample(definition, sample, mix, pcm16, outputOffset))
      return true;
    zpdCache->samples[key] = old;
    zpdCache->decodedOffsets[key] = oldDecoded;
    zpdCache->sourceSize = outputOffset;
    return false;
  }
  if (!file) {
    zpdCache->samples[key] = sample;
    zpdCache->decodedOffsets[key] = zpdCache->decodedOffsets[definition.source_key];
    invalidateZMusicPcmCache();
  }
  return true;
}

struct SampleImport {
  String& label;
  const uint8_t* block;
  bool definedByBlock[ZMUSIC_ZPD_SAMPLES] = {};
  bool cacheReady;
  bool hasData;
  String listLabel;
  const char* listError = nullptr;

  SampleImport(String& label, const uint8_t* block, bool ready)
      : label(label), block(block), cacheReady(ready), hasData(ready) {}

  void rememberBlockSamples() {
    if (!hasData) return;
    for (unsigned key = 0; key < ZMUSIC_ZPD_SAMPLES; ++key)
      definedByBlock[key] = zpdCache->samples[key].size != 0;
  }

  bool read(const uint8_t* data, size_t size, const String& folder, unsigned depth = 0,
            bool beforeBlock = false) {
    bool complete = true;
    size_t cursor = 0;
    ZMusicSampleDefinition definition;
    const uint8_t* list;
    while (zmusic_next_pcm_record(data, size, &cursor, &definition, &list)) {
      const bool overwrittenByBlock = data ? beforeBlock : block && definition.record < block;
      if (list) {
        if (*list) {
          String name = pcmFilename(list, std::strlen(reinterpret_cast<const char*>(list)));
          if (name.lastIndexOf('.') <= name.lastIndexOf('/')) {
            const String found = findPcmList(folder, name, ".CNF", ".ZPL");
            name = found.isEmpty() ? name + ".CNF" : found;
          }
          const bool loaded = readList(pcmPath(folder, name), folder, depth, overwrittenByBlock);
          complete &= loaded;
          if (!depth) {
            if (listLabel.isEmpty()) listLabel = name;
            if (!loaded && !listError) listError = " (PCM error)";
          }
        }
        continue;
      }
      // 共通コマンドで後から読み込んだ ZPD に同じキーがあれば、そちらを使う。
      if (overwrittenByBlock && definedByBlock[definition.key]) continue;
      const uint8_t* file = definition.filename;
      const String name = file ? pcmFilename(file, std::strlen(reinterpret_cast<const char*>(file)))
                               : String(definition.source_key);
      if (!cacheReady && allocatePcmCache()) {
        resetPcmCache();
        cacheReady = true;
      }
      const bool loaded = cacheReady && applySampleDefinition(definition, folder, name);
      if (!loaded) Serial.printf("Z-MUSIC PCM: cannot define key %u from %s\n", definition.key,
                                 name.c_str());
      if (!depth && label.isEmpty()) label = loaded ? name : name + " (missing)";
      hasData |= loaded;
      complete &= loaded;
    }
    return complete;
  }

  bool readList(const String& path, const String& folder, unsigned depth, bool beforeBlock) {
    if (depth >= 8) {
      Serial.printf("Z-MUSIC ADPCM_LIST: too many nested lists at %s\n", path.c_str());
      return false;
    }
    File file = SD.open(path);
    const size_t size = file && !file.isDirectory() ? file.size() : 0;
    if (!size || size > MAX_ZMD_SIZE) {
      listError = !file ? " (missing)" : " (invalid list)";
      Serial.printf("Z-MUSIC ADPCM_LIST: cannot read %s\n", path.c_str());
      return false;
    }
    // 単独で読み込んだリストだけを再利用する。相対パスの基準も一致させる。
    const time_t date = file.getLastWrite();
    if (!depth && cachedListPath.equalsIgnoreCase(path) &&
        cachedListFolder.equalsIgnoreCase(folder) && cachedListSize == size &&
        cachedListDate == date) {
      cacheReady = hasData = true;
      Serial.printf("Z-MUSIC PCM list cache hit: %s\n", path.c_str());
      return true;
    }
    const bool standalone = !depth && !cacheReady;
    using Buffer = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;
    Buffer source(static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
                  heap_caps_free);
    if (!source || file.read(source.get(), size) != size) {
      listError = source ? " (read error)" : " (no memory)";
      Serial.printf("Z-MUSIC ADPCM_LIST: cannot read %s\n", path.c_str());
      return false;
    }
    file.close();
    unsigned line;
    const char* error;
    // リストの処理中は加工用PCMと同時に保持するため、必要な分だけ確保する。
    const size_t capacity = compileZms(source.get(), size, nullptr, MAX_ZMD_SIZE, line, error);
    Buffer compiled(nullptr, heap_caps_free);
    if (capacity) {
      compiled.reset(static_cast<uint8_t*>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
      if (!compiled) {
        listError = " (no memory)";
        Serial.printf("Z-MUSIC ADPCM_LIST: cannot allocate %u bytes for %s\n",
                      static_cast<unsigned>(capacity), path.c_str());
        return false;
      }
    }
    const size_t compiledSize = capacity
        ? compileZms(source.get(), size, compiled.get(), capacity, line, error) : 0;
    if (!compiledSize) {
      listError = " (invalid list)";
      Serial.printf("Z-MUSIC ADPCM_LIST: %s:%u: %s\n", path.c_str(), line, error);
      return false;
    }
    source.reset();
    // 原版の self_output はリストを開く前後でカレントディレクトリを変えない。
    const bool complete = read(compiled.get(), compiledSize, folder, depth + 1, beforeBlock);
    if (standalone && complete && hasData) {
      cachedListPath = path;
      cachedListFolder = folder;
      cachedListSize = size;
      cachedListDate = date;
    }
    return complete;
  }
};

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

std::atomic<uint32_t> midiDelayUs{20000};
enum class LocalKind : uint8_t { Opm, Note, Pcm, Volume };
struct LocalEvent {
  uint32_t tickUs;
  LocalKind kind;
  uint8_t channel;
  int16_t value;
  uint8_t mode, volume, pan;
};
constexpr unsigned kLocalCapacity = 2048;
LocalEvent* localEvents;
unsigned localRead, localWrite;
uint32_t localTickUs;
bool delayLocal;

void resetLocalOutput() {
  delayLocal = false;
  localRead = localWrite = 0;
}

void drainLocalOutput(uint32_t now, bool flush = false);

bool deferLocal(LocalKind kind, uint8_t channel, int value,
                uint8_t mode = 0, uint8_t volume = 0, uint8_t pan = 0) {
  if (!delayLocal) return false;
  if (localWrite - localRead == kLocalCapacity) {
    // 過密な曲でもキーオフを捨てず、以降は即時出力に戻す。
    delayLocal = false;
    drainLocalOutput(0, true);
    Serial.println("Z-MUSIC: local output queue full, MIDI compensation disabled.");
    return false;
  }
  localEvents[localWrite++ % kLocalCapacity] = {
      localTickUs, kind, channel, static_cast<int16_t>(value), mode, volume, pan};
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
  if (deferLocal(LocalKind::Pcm, channel, sampleId, mode, volume, pan)) {
    return play;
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
  if (deferLocal(LocalKind::Volume, channel, volume)) return;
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
  // 効果音の上書き禁止判定には、送出待ちの直近の開始・停止も反映する。
  for (unsigned i = localWrite; i != localRead; --i) {
    const LocalEvent& event = localEvents[(i - 1) % kLocalCapacity];
    if (event.kind == LocalKind::Pcm && event.channel == channel) return event.value >= 0;
  }
  portENTER_CRITICAL(&okim6258Mux);
  const bool playing = okim6258.state.currentBlockId[channel] >= 0;
  portEXIT_CRITICAL(&okim6258Mux);
  return playing;
}

void writeOpm(uint8_t reg, uint8_t value) {
  if (deferLocal(LocalKind::Opm, reg, value)) return;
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
  if (deferLocal(LocalKind::Note, channel, note)) return;
  KeyBoard.set(YM2151, channel, note < 12 ? NoteInfo{0, 0} : NoteInfo{note / 12 - 1, note % 12});
}

void drainLocalOutput(uint32_t now, bool flush) {
  // 待機中のイベントにも現在の設定を適用し、送出順を保つ。
  const uint32_t delayUs = midiDelayUs.load(std::memory_order_relaxed);
  const bool resume = delayLocal;
  delayLocal = false;
  while (localRead != localWrite) {
    const LocalEvent& event = localEvents[localRead % kLocalCapacity];
    if (!flush && now - event.tickUs < delayUs) break;
    ++localRead;
    switch (event.kind) {
      case LocalKind::Opm: writeOpm(event.channel, event.value); break;
      case LocalKind::Note: showNote(event.channel, event.value); break;
      case LocalKind::Volume: setPcmVolume(event.channel, event.value); break;
      case LocalKind::Pcm:
        outputPcm(event.channel, event.value, event.mode, event.volume, event.pan);
        break;
    }
  }
  delayLocal = resume;
}

void writeMidi(const uint8_t* data, size_t size) {
  if (!midiWriteFailed && !otg_send_midi_bytes(data, size)) midiWriteFailed = true;
}

void writeMidiSetup(const uint8_t* data, size_t size) {
  if (midiWriteFailed) return;
  const uint64_t now = micros64();
  writeMidi(data, size);
  if (midiWriteFailed) return;
  // USB 転送完了後も USB-DIN 変換器内に残る初期化データを考慮する。
  midiSetupReadyUs = std::max(now, midiSetupReadyUs) + size * 320ULL;
  static constexpr uint8_t gsReset[] = {0x42, 0x12, 0x40, 0, 0x7f, 0, 0x41, 0xf7};
  if (size == 11 && data[0] == 0xf0 && data[1] == 0x41 &&
      std::memcmp(data + 3, gsReset, sizeof(gsReset)) == 0) {
    // リセット中に続く音色・エフェクト設定を送らない。
    const uint64_t deadline = micros64() + 1000000;
    while (otg_midi_stream_pending() || micros64() < midiSetupReadyUs) {
      if (micros64() >= deadline || otg_midi_connection() != midiConnection) {
        midiWriteFailed = true;
        return;
      }
      vTaskDelay(1);
    }
    delay(100);
  }
}

void sendMidiDump(const uint8_t* filename, size_t length) {
  if (midiWriteFailed) return;
  String name = pcmFilename(filename, length);
  if (name.lastIndexOf('.') <= name.lastIndexOf('/')) name += ".MDD";
  const String path = pcmPath(midiFolder, name);
  File file = SD.open(path);
  if (!file || file.isDirectory()) {
    Serial.printf("Z-MUSIC MIDI: cannot read %s\n", path.c_str());
    return;
  }
  uint8_t buffer[256];
  while (!midiWriteFailed) {
    const size_t size = file.read(buffer, sizeof(buffer));
    if (!size) break;
    writeMidiSetup(buffer, size);
  }
}

void resetMidiPlayback() {
  if (midiStreaming) MIDI.reset();
  zmusic_enable_midi(nullptr);
  watchMidiConnection = midiStreaming = midiSetupPending = midiEnding = midiWriteFailed = false;
}

void stopZMusic() {
  if (delayLocal) {
    resetLocalOutput();
    for (uint8_t ch = 0; ch < 8; ++ch) {
      writeOpm(8, ch);
      showNote(ch, -1);
      if (okim6258.state.zmusicPcmActive) outputPcm(ch, -1, 0, 0, 0);
    }
  }
  resetMidiPlayback();
  zmusic_stop();
  ND::canPlay = false;
  cancelPlayHoldCountdown();
  ND::isPaused = false;
  Leds.resetBeat();
  if (okim6258.state.zmusicPcmActive) nju72342.panMute();
}

void interruptMidiPlayback() {
  stopZMusic();
  midiInterrupted.store(true);
}

void finishSong() {
  stopZMusic();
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

ZMusicLoadResult prepareZMusic(const uint8_t* data, size_t size, const String& folder,
                              const String& filename) {
  midiInterrupted.store(false);
  resetLocalOutput();
  firstTick = nextTick = 0;
  // The file loader has already reset USB output before replacing the song data.
  watchMidiConnection = midiStreaming = midiSetupPending = midiEnding = midiWriteFailed = false;
  elapsedSeconds.store(0, std::memory_order_relaxed);
  pcmPan = PAN_CENTER;
  const size_t workspaceSize = zmusic_workspace_size();
  if (!workspace) workspace = heap_caps_malloc(workspaceSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const VoiceBank* bank = zmusic_has_zmd_header(data, size) && !filename.equalsIgnoreCase("NEIRO.ZMS")
                              ? loadNeiro(folder) : nullptr;
  neiroLoaded = bank != nullptr;
  if (bank) Serial.printf("Z-MUSIC FM bank: %s\n", bank->path.c_str());
  const ZMusicLoadResult result = zmusic_load_with_bank(
      data, size, {writeOpm, showNote}, workspace, workspaceSize,
      bank ? bank->data.get() : nullptr, bank ? bank->size : 0);
  tempoBpm.store(result == ZMUSIC_INVALID ? 0 : zmusic_tempo_bpm(), std::memory_order_relaxed);
  return result;
}

void setZMusicMidiDelayMs(uint32_t delayMs) {
  midiDelayUs.store(delayMs * 1000u, std::memory_order_relaxed);
}

bool prepareZMusicMidi(const String& folder) {
  if (ND::currentMode != MODE_MIDI || !zmusic_has_midi_output()) return false;
  watchMidiConnection = true;
  midiConnection = otg_midi_connection();
  midiStreaming = otg_begin_midi_stream(midiConnection);
  if (!midiStreaming) return false;
  if (!localEvents) {
    localEvents = static_cast<LocalEvent*>(heap_caps_malloc(
        sizeof(LocalEvent) * kLocalCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  delayLocal = localEvents != nullptr;
  midiFolder = folder;
  midiSetupPending = true;
  zmusic_enable_midi(writeMidi);
  return true;
}

bool zMusicMidiInterrupted() {
  return midiInterrupted.load();
}

void monitorZMusicMidi() {
  // Starting or stopping USB MIDI in the middle would skip the song's initial settings.
  if (watchMidiConnection && otg_midi_connection() != midiConnection) interruptMidiPlayback();
}

void invalidateZMusicPcmCache() {
  cachedListPath = "";
  cachedListFolder = "";
  cachedZpdPath = "";
  cachedZpdSize = 0;
}

String prepareZMusicPcm(const String& folder, bool& playable, bool& hlzd) {
  size_t length;
  const uint8_t* reference = zmusic_zpd_name(&length);
  String label;
  String blockListPath;
  bool hasData = false;
  hlzd = false;
  if (reference) {
    label = pcmFilename(reference, length);
    if (label.lastIndexOf('.') <= label.lastIndexOf('/')) label += ".ZPD";
    const String path = pcmPath(folder, label);
    hasData = loadZpd(path);
    hlzd = hasData && zpdCache->hlzd;
    if (!hasData) {
      if (!SD.exists(path)) {
        const String base = label.substring(0, label.lastIndexOf('.'));
        const String name = findPcmList(folder, base, ".ZPL", ".CNF");
        if (!name.isEmpty()) {
          label = name;
          blockListPath = pcmPath(folder, name);
        }
      }
      if (blockListPath.isEmpty()) {
        Serial.printf("ZPD: cannot load %s\n", path.c_str());
        label += " (missing)";
      }
    }
  }

  // SION2's AUTOEXEC.BAT preloads -Bsion2.zpd alongside -sneiro.zms.
  // Explicit sample definitions and lists take precedence over this fallback.
  if (!reference && neiroLoaded && zmusic_has_pcm_track()) {
    size_t cursor = 0;
    ZMusicSampleDefinition definition;
    const uint8_t* list;
    if (!zmusic_next_pcm_record(nullptr, 0, &cursor, &definition, &list)) {
      const String path = pcmPath(folder, "SION2.ZPD");
      if (SD.exists(path)) {
        hasData = loadZpd(path);
        hlzd = hasData && zpdCache->hlzd;
        label = hasData ? "SION2.ZPD" : "SION2.ZPD (load error)";
      }
    }
  }
  SampleImport samples(label, reference, hasData);
  if (!blockListPath.isEmpty()) {
    const int slash = blockListPath.lastIndexOf('/');
    const String listFolder = slash > 0 ? blockListPath.substring(0, slash) : String("/");
    if (!samples.readList(blockListPath, listFolder, 0, false))
      label += samples.listError ? samples.listError : " (PCM error)";
  }
  samples.rememberBlockSamples();
  samples.read(nullptr, 0, folder);
  if (!reference && !samples.listLabel.isEmpty()) {
    label = samples.listLabel;
    if (samples.listError) label += samples.listError;
  }
  if (!samples.hasData) return label;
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
  if (midiWriteFailed) {
    Serial.println("Z-MUSIC MIDI: USB output interrupted.");
    interruptMidiPlayback();
    return;
  }
  if (nju72342.fadeOutStatus == FADEOUT_COMPLETED) {
    finishSong();
    return;
  }

  if (midiSetupPending) {
    midiSetupPending = false;
    midiSetupReadyUs = 0;
    zmusic_enable_midi(writeMidiSetup);
    zmusic_send_midi_setup(sendMidiDump);
    zmusic_enable_midi(writeMidi);
    return;
  }
  if (localRead != localWrite) drainLocalOutput(micros64());
  if (midiStreaming && (nextTick == 0 || midiEnding) && otg_midi_stream_pending()) return;
  if (midiEnding) {
    if (localRead != localWrite) return;
    finishSong();
    return;
  }

  const uint64_t now = micros64();
  if (midiStreaming && nextTick == 0 && now < midiSetupReadyUs) return;
  if (nextTick == 0) firstTick = nextTick = now;
  if (now < nextTick) return;
  localTickUs = now;

  Leds.tickBeat(zmusic_whole_note_ticks(), zmusic_interval_us());
  if (midiStreaming) otg_set_midi_tick(true);
  const bool playing = zmusic_tick();
  if (midiStreaming) otg_set_midi_tick(false);
  if (!playing) {
    size_t offset;
    uint8_t command;
    if (zmusic_command_error(&offset, &command)) {
      stopZMusic();
      Serial.printf("ZMD2: unsupported or invalid command %02X at offset %u\n", command,
                    static_cast<unsigned>(offset));
    } else if (midiStreaming) {
      zmusic_stop();
      midiEnding = true;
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
    if (midiStreaming) otg_fade_midi_stream(ndConfig.get(CFG_FADEOUT));
  }
}
