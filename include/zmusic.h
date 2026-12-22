#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool zmusic_has_zmd_header(const uint8_t* data, size_t size);
bool zmusic_has_zmd3_header(const uint8_t* data, size_t size);
bool zmusic_is_zmd2_file(const uint8_t* data, size_t size);

typedef enum {
  ZMUSIC_INVALID,
  ZMUSIC_NO_FM,
  ZMUSIC_READY,
  ZMUSIC_VOICE_BANK,
  ZMUSIC_PCM_BANK,
  ZMUSIC_CONTROL_DATA,
  ZMUSIC_TIMING_DATA,
} ZMusicLoadResult;

typedef struct {
  void (*write_opm)(uint8_t reg, uint8_t value);
  void (*set_note)(uint8_t channel, int note);
} ZMusicOutput;

size_t zmusic_workspace_size(void);
ZMusicLoadResult zmusic_load_with_bank(const uint8_t* data, size_t size, ZMusicOutput output,
                                       void* workspace, size_t workspace_size,
                                       const uint8_t* bank, size_t bank_size);
// workspace は曲データと重ならず、再生終了まで有効な malloc 相当の整列領域。
ZMusicLoadResult zmusic_load(const uint8_t* data, size_t size, ZMusicOutput output,
                            void* workspace, size_t workspace_size);
// ポインタは読み込んだ曲データを参照し、次の読み込みまで有効。
const uint8_t* zmusic_comment(size_t* length);
// メタデータから判明した MIDI 機器。index は 0 始まりで、末尾は NULL。
bool zmusic_midi_is_la_only(void);
const char* zmusic_midi_device_name(unsigned index);
typedef void (*ZMusicMidiOutput)(const uint8_t* data, size_t size);
typedef void (*ZMusicMidiDump)(const uint8_t* filename, size_t length);
bool zmusic_has_midi_output(void);
void zmusic_enable_midi(ZMusicMidiOutput output);
void zmusic_send_midi_setup(ZMusicMidiDump send_dump);
const uint8_t* zmusic_zpd_name(size_t* length);
const uint8_t* zmusic_sample_file(unsigned key);
typedef struct {
  const uint8_t* filename;
  const uint8_t* record;
  uint16_t key, source_key, pitch, volume, mix_key, mix_delay, cut_offset, cut_size, fade_offset;
  uint8_t reverse, fade_mode, fade_level;
} ZMusicSampleDefinition;
// cursor は 0 で初期化する。ZMD2 共通コマンド内の $40 を出現順に読む。
bool zmusic_next_sample_definition(size_t* cursor, ZMusicSampleDefinition* definition);
// data を省略すると現在の曲を使う。$60 の場合は list にファイル名を返す。
bool zmusic_next_pcm_record(const uint8_t* data, size_t size, size_t* cursor,
                            ZMusicSampleDefinition* definition, const uint8_t** list);
// sample < 0 はキーオフ。mode は Z-MUSIC v2 の @F。
typedef bool (*ZMusicPcmOutput)(uint8_t channel, int sample, uint8_t mode,
                               uint8_t volume, uint8_t pan);
typedef void (*ZMusicPcmVolume)(uint8_t channel, uint8_t volume);
typedef bool (*ZMusicPcmPlaying)(uint8_t channel);
bool zmusic_has_pcm_track(void);
bool zmusic_enable_pcm(ZMusicPcmOutput output, ZMusicPcmVolume set_volume,
                       ZMusicPcmPlaying is_playing);

enum { ZMUSIC_ZPD_SAMPLES = 512 };
enum { ZMUSIC_MIN_TEMPO = 20, ZMUSIC_MAX_TEMPO = 5000 };
typedef struct {
  uint32_t offset, size;
} ZMusicPcmSample;
bool zmusic_read_zpd(const uint8_t* data, size_t size, ZMusicPcmSample* samples);
// @F でADPCMとして使われる可能性のあるサンプルを開く時点で調べる。
void zmusic_plan_adpcm(bool samples[ZMUSIC_ZPD_SAMPLES]);
bool zmusic_tick(void);
void zmusic_stop(void);
uint32_t zmusic_interval_us(void);
uint16_t zmusic_whole_note_ticks(void);
// テンポ指定がない曲は 0 を返す。
uint16_t zmusic_tempo_bpm(void);
bool zmusic_reached_loop_count(unsigned count);
bool zmusic_command_error(size_t* offset, uint8_t* command);

#ifdef __cplusplus
}

class String;
ZMusicLoadResult prepareZMusic(const uint8_t* data, size_t size, const String& folder, const String& filename);
String prepareZMusicPcm(const String& folder, bool& playable, bool& hlzd);
void setZMusicMidiDelayMs(uint32_t delayMs);
bool prepareZMusicMidi(const String& folder);
void monitorZMusicMidi();
bool zMusicMidiInterrupted();
void warmupZMusicPcm();
void invalidateZMusicPcmCache();
void processZMusic();
uint32_t zmusicElapsedSeconds();
uint16_t zmusicTempoBpm();

// ZMS v2 をメモリ上の ZMD2 に変換する。入出力領域は重ねない。
// 成功時は出力バイト数、失敗時は 0 とエラーの行番号・理由を返す。
// 未割り当ての MML は、トラック数0の ZMD2 として共通データを出力する。
// dest == nullptr で出力サイズを見積もる。capacity は出力上限。
size_t compileZms(const uint8_t* source, size_t length, uint8_t* dest, size_t capacity,
                  unsigned& errorLine, const char*& error, bool* unassignedMml = nullptr);
#endif
