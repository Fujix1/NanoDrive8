/*
 * Nano Drive ZMD v2 playback
 *
 * Based on the Z-MUSIC SYSTEM v2.08 format and driver behavior.
 * Original Z-MUSIC SYSTEM and default FM voice data:
 * Copyright (C) 1991, 1992, 1993, 1994 Zenji Nishikawa (ZENJI SOFT).
 * Reference repository: kg68k/zmusic2.
 */

#include "zmusic.h"
#include "midi_devices.h"

#include <limits.h>
#include <string.h>

enum { FM_CHANNELS = 8, MIDI_FIRST = 9, MIDI_LAST = 24, MAX_TRACKS = 80,
       VOICE_SIZE = 55, MAX_VOICES = 200 };
enum { FIRST_USER_WAVE = 8, USER_WAVES = 24 };
enum { SYNC_IDLE, SYNC_RECEIVED, SYNC_WAITING };

typedef struct {
  size_t marker;
  uint8_t count;
  uint8_t iteration;
} Repeat;

typedef struct {
  const uint8_t* data;
  uint32_t wave_ticks;
  uint16_t interval, wait;
  int16_t level, step;
  uint8_t index, fraction, remainder;
  int8_t direction, chain;
  bool pending;
} PitchSequence;

typedef struct {
  const uint8_t* data;
  uint32_t wave_ticks;
  uint16_t interval, wait;
  uint8_t index, increment, remainder, mask;
  int8_t depth, level, direction, step;
  bool pending, chain;
} AmplitudeSequence;

typedef struct {
  size_t start, end, pc, loop;
  size_t segno, coda;
  bool dc_taken, ds_taken;
  uint8_t debug_skip;
  unsigned loops;
  uint16_t step, gate;
  uint8_t number, sync_state;
  uint8_t channel, pan, pan_position, attenuation, velocity, feedback_algorithm, operators;
  uint8_t saved_velocity;
  uint8_t pcm_mode, pcm_bank;
  uint8_t user_work;
  bool damper, zero_length_chord;
  uint8_t damper_next;
  uint8_t levels[4];
  const uint8_t* voice;
  bool active, key_on, suppress_key_off, sync_lfo, has_voice, fm_pitch_active;
  bool fm_pmod_active;  // p_pmod_flg is distinct from the p_pmod_sw setting.
  uint8_t note;
  uint8_t chord_notes[8], chord_count, chord_next, chord_delay, chord_wait;
  uint8_t midi_notes[8], midi_note_count, midi_maker, midi_device, midi_model;
  uint8_t midi_arcc, midi_arcc_reset, midi_arcc_base, midi_modulation;
  int8_t midi_mod_mode, midi_arcc_mode;
  bool midi_bend_tie, midi_events;
  int16_t midi_pitch;
  int32_t midi_tie_pitch;
  uint8_t aftertouch[8], aftertouch_level, aftertouch_index;
  uint16_t aftertouch_wait, aftertouch_step;
  bool aftertouch_enabled, aftertouch_pending;
  int8_t fade_direction;
  uint8_t fade_gain, fade_speed, fade_fraction;
  int16_t detune, slide_step, modulation_depth;
  int16_t bend_delta;
  uint16_t bend_delay;
  bool bend_enabled, bend_slide;
  int32_t slide_pitch;
  int8_t slide_direction;
  uint8_t slide_fraction, slide_remainder;
  uint16_t slide_delay;
  bool modulation_enabled, modulation_hold, am_enabled, am_hold, reset_levels;
  uint8_t modulation_wave, am_wave, am_mask;
  uint16_t modulation_delay, modulation_wait, modulation_speed;
  uint16_t am_delay, am_wait, am_speed;
  uint32_t modulation_phase, am_phase;
  PitchSequence pitch_sequence;
  AmplitudeSequence am_sequence;
  int8_t am_depth, am_level;
  Repeat repeats[8];
  uint8_t repeat_depth;
} Track;

typedef struct {
  const uint8_t* samples;
  uint16_t count, loop;
  uint8_t mode;
} Wave;

typedef struct {
  Track tracks[MAX_TRACKS];
  uint8_t voices[MAX_VOICES][VOICE_SIZE];
  Wave waves[USER_WAVES];
  const uint8_t* sample_files[ZMUSIC_ZPD_SAMPLES];
} ZMusicWorkspace;

typedef struct {
  const uint8_t* data;
  size_t cursor;
  size_t end;
} Reader;

static const uint8_t default_voice[VOICE_SIZE] = {
    // AF, OM, WF, SYNC, LFRQ, PMD, AMD, PMS, AMS, PAN, reserved
    0x3a, 15, 2, 0, 0xdc, 0, 0, 0, 0, 3, 0,
    // AR, D1R, D2R, RR, D1L, TL, KS, MUL, DT1, DT2, AME
    28, 4, 0, 5, 1, 37, 2, 1, 7, 0, 0,
    22, 9, 1, 2, 1, 47, 2, 12, 0, 0, 0,
    29, 4, 3, 6, 1, 37, 1, 3, 3, 0, 0,
    15, 7, 0, 5, 10, 0, 2, 1, 0, 0, 1,
};  // Z-MUSIC v2.08 neiro_ (既定音色)

static const uint8_t slot_operator[] = {0, 2, 1, 3};
static const uint8_t carriers[] = {8, 8, 8, 8, 10, 14, 14, 15};
static const uint8_t key_codes[] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14};

static const uint8_t* song;
static size_t common_end;
static const uint8_t* song_comment;
static size_t song_comment_length;
static Track* tracks;
static Track* voice_owner[FM_CHANNELS];
static Track* key_owner[FM_CHANNELS];
static uint8_t key_notes[FM_CHANNELS];
static unsigned track_count;
static Wave* waves;
static const uint8_t** sample_files;
static uint8_t (*voices)[VOICE_SIZE];
static ZMusicOutput output;
static ZMusicMidiOutput midi_output;
static ZMusicPcmOutput pcm_output;
static ZMusicPcmVolume pcm_volume;
static ZMusicPcmPlaying pcm_playing;
static Track* pcm_owner[8];
static uint16_t pcm_id[8];
static uint8_t pcm_effect_mode, pcm_effect_pan;
static bool pcm_effect_protected;
static const uint8_t* zpd_name;
static size_t zpd_name_length;
static uint32_t tempo_base;
static uint16_t tempo, timer_value;
static bool uses_midi, has_midi_output;
static uint32_t midi_devices_found;
static uint16_t whole_note_ticks;
static bool explicit_tempo;
static bool command_failed;
static uint8_t failed_command;
static size_t failed_offset;

static bool is_midi_channel(unsigned channel) {
  return channel >= MIDI_FIRST && channel <= MIDI_LAST;
}

static bool is_pcm_channel(unsigned channel) {
  return channel == FM_CHANNELS || (channel > MIDI_LAST && channel < 32);
}

bool zmusic_has_zmd_header(const uint8_t* data, size_t size) {
  static const uint8_t id[] = {0x10, 'Z', 'm', 'u', 'S', 'i', 'C'};
  return data && size >= sizeof(id) + 1 && memcmp(data, id, sizeof(id)) == 0 &&
         (data[sizeof(id)] == 0x10 || data[sizeof(id)] == 0x11 ||
          data[sizeof(id)] == 0x15 || (data[sizeof(id)] & 0xf0) == 0x20);
}

static size_t common_voice_size(const Reader* reader, uint8_t command) {
  // 旧識別値 $10 の $1b は PAN まで。LFO の7項目は後の形式で追加された。
  return command == 0x1b && reader->data[7] == 0x10 ? 48 : VOICE_SIZE;
}

static const uint8_t* take(Reader* reader, size_t count) {
  if (count > reader->end - reader->cursor) return NULL;
  const uint8_t* bytes = reader->data + reader->cursor;
  reader->cursor += count;
  return bytes;
}

static unsigned be16(const uint8_t* data) {
  return (unsigned)data[0] << 8 | data[1];
}

static uint32_t be32(const uint8_t* data) {
  return (uint32_t)be16(data) << 16 | be16(data + 2);
}

bool zmusic_has_zmd3_header(const uint8_t* data, size_t size) {
  static const uint8_t id[] = {0x1a, 'Z', 'm', 'u', 'S', 'i', 'C', 0x30};
  // Z-MUSIC v3 マニュアル 12.1。ヘッダは空の ZMD にも存在する。
  const size_t header_size = 72;
  if (!data || size < header_size || memcmp(data, id, sizeof(id)) != 0) return false;
  const uint32_t declared_size = be32(data + 0x14);
  return declared_size >= header_size && declared_size <= size;
}

static int signed_word(const uint8_t* data) {
  const unsigned value = be16(data);
  return value < 0x8000 ? (int)value : (int)value - 0x10000;
}

static int clamp(int value, int min, int max) {
  if (value < min) return min;
  if (value > max) return max;
  return value;
}

static void set_tempo(uint16_t bpm) {
  tempo = bpm;
  // 原版の calc_tm_b_ は16ビットの除数で割り、余りがあれば切り上げる。
  const uint16_t divisor = (uint16_t)(bpm * 16u);
  if (!divisor || tempo_base / divisor > UINT16_MAX) return;
  const unsigned counts = tempo_base / divisor + (tempo_base % divisor != 0);
  timer_value = (uint16_t)(256u - counts);
}

static void set_timer(uint16_t value) {
  timer_value = value;
  // 原版の gyakusan_tm_b と同じ16ビット演算でテンポを逆算する。
  const uint16_t divisor = (uint16_t)((256u - value) * 16u);
  if (divisor && tempo_base / divisor <= UINT16_MAX)
    tempo = (uint16_t)(tempo_base / divisor + (tempo_base % divisor != 0));
}

static void read_midi_data(const uint8_t* data, size_t size) {
  if (size) uses_midi = has_midi_output = true;
  size_t start = size;
  for (size_t i = 0; i < size; ++i) {
    if (data[i] == 0xf0) {
      start = i;
    } else if (data[i] == 0xf7) {
      if (start < i) midi_read_sysex(&midi_devices_found, data + start + 1, i - start - 1);
      start = size;
    } else if (data[i] >= 0x80 && data[i] < 0xf8) {
      start = size;
    }
  }
}

static const uint8_t* take_midi_data(Reader* reader, size_t* size) {
  const uint8_t* length = take(reader, 2);
  if (!length) return NULL;
  *size = be16(length);
  return take(reader, *size);
}

static const uint8_t* take_string(Reader* reader) {
  const uint8_t* start = reader->data + reader->cursor;
  const uint8_t* end = memchr(start, 0, reader->end - reader->cursor);
  if (!end) return NULL;
  reader->cursor = end - reader->data + 1;
  return start;
}

static bool take_sample_definition(Reader* reader, ZMusicSampleDefinition* definition) {
  const uint8_t* args = take(reader, 19);
  if (!args) return false;
  *definition = (ZMusicSampleDefinition){
    .record = args,
    .key = be16(args), .pitch = be16(args + 2), .volume = be16(args + 4),
    .mix_delay = be16(args + 6), .mix_key = be16(args + 8),
    .cut_offset = be16(args + 10), .cut_size = be16(args + 12), .reverse = args[14],
    .fade_offset = be16(args + 15), .fade_mode = args[17], .fade_level = args[18]
  };
  if (definition->key >= ZMUSIC_ZPD_SAMPLES || definition->pitch > 24 || definition->volume > 300 ||
      (definition->mix_key >= ZMUSIC_ZPD_SAMPLES && definition->mix_key != 0xffff) ||
      definition->fade_level > 127) return false;
  if (reader->cursor == reader->end) return false;
  if (reader->data[reader->cursor]) {
    definition->filename = take_string(reader);
    return definition->filename != NULL;
  }
  const uint8_t* index = take(reader, 4);
  if (!index || be32(index) >= ZMUSIC_ZPD_SAMPLES) return false;
  definition->source_key = be16(index + 2);
  return true;
}

static bool read_voice(Reader* reader, uint8_t command) {
  const size_t voice_size = common_voice_size(reader, command);
  const uint8_t* args = take(reader, 1 + voice_size);
  if (!args || args[0] == 0 || args[0] > MAX_VOICES) return false;
  uint8_t* voice = voices[args[0] - 1];
  const uint8_t* params = args + 1;
  if (command == 0x04) {
    memcpy(voice, params, VOICE_SIZE);
  } else {
    voice[0] = (params[45] & 7) << 3 | (params[44] & 7);
    voice[1] = params[46];
    if (voice_size == VOICE_SIZE) memcpy(voice + 2, params + 48, 7);
    else memset(voice + 2, 0, 7);
    voice[9] = params[47];
    memcpy(voice + 11, params, 44);
  }
  return true;
}

static bool read_common_commands(Reader* reader, const uint8_t** comment, size_t* comment_length,
                                 bool* has_voices, bool* has_samples) {
  for (;;) {
    const uint8_t* command = take(reader, 1);
    if (!command) return false;
    const uint8_t* args;
    switch (*command) {
      case 0xff:
        return (reader->cursor % 2 == 0) || take(reader, 1);
      case 0x04:
      case 0x1b: {
        if (!read_voice(reader, *command)) return false;
        *has_voices = true;
        break;
      }
      case 0x05:
        args = take(reader, 2);
        if (!args) return false;
        set_tempo(clamp(be16(args), ZMUSIC_MIN_TEMPO, ZMUSIC_MAX_TEMPO));
        explicit_tempo = true;
        break;
      case 0x42:
        args = take(reader, 5);
        if (!args || !args[0]) return false;
        whole_note_ticks = args[0];
        tempo_base = be32(args + 1);
        break;
      case 0x4a: {
        args = take(reader, 6);
        if (!args) return false;
        const unsigned count = be16(args);
        const unsigned number = args[2];
        const unsigned loop = be16(args + 4);
        if (!count || number < FIRST_USER_WAVE || number >= FIRST_USER_WAVE + USER_WAVES ||
            args[3] > 2 || loop > count) return false;
        const uint8_t* samples = take(reader, count * 2);
        if (!samples) return false;
        waves[number - FIRST_USER_WAVE] = (Wave){samples, count, loop, args[3]};
        break;
      }
      case 0x15:
        if (!take(reader, 1)) return false;
        break;
      case 0x18: {
        size_t size;
        args = take_midi_data(reader, &size);
        if (!args) return false;
        read_midi_data(args, size);
        break;
      }
      case 0x40: {
        ZMusicSampleDefinition definition;
        if (!take_sample_definition(reader, &definition)) return false;
        *has_samples = true;
        sample_files[definition.key] = definition.filename;
        break;
      }
      case 0x60:
      case 0x61:
      case 0x62:
      case 0x63:
      case 0x7f: {
        const uint8_t* start = reader->data + reader->cursor;
        const uint8_t* end = memchr(start, 0, reader->end - reader->cursor);
        if (!end) return false;
        reader->cursor = end - reader->data + 1;
        if (*command == 0x60 && start != end) *has_samples = true;
        if (*command == 0x63 && start != end) {
          zpd_name = start;
          zpd_name_length = end - start;
        }
        if (*command == 0x62 && start != end) {
          uses_midi = has_midi_output = true;
          midi_read_names(&midi_devices_found, start, end);
        }
        if (*command == 0x7f) midi_read_names(&midi_devices_found, start, end);
        if (*command == 0x7f && !*comment) {
          while (start < end && *start <= ' ') ++start;
          if (start < end) {
            *comment = start;
            *comment_length = end - start;
          }
        }
        break;
      }
      case 0x7e:
        break;
      default:
        return false;
    }
  }
}

static bool next_common_reference(const uint8_t* data, size_t length, size_t* cursor,
                                  ZMusicSampleDefinition* definition,
                                  const uint8_t** payload, size_t* midi_size, bool* midi_dump, bool import_voices) {
  if (!data) {
    data = song;
    length = common_end;
  } else if (!zmusic_has_zmd_header(data, length)) {
    return false;
  }
  if (!data || length < 8) return false;
  *payload = NULL;
  Reader reader = {data, *cursor ? *cursor : 8, length};
  while (reader.cursor < reader.end) {
    const unsigned command = *take(&reader, 1);
    size_t size;
    switch (command) {
      case 0x40: {
        ZMusicSampleDefinition sample;
        if (!take_sample_definition(&reader, &sample)) return false;
        if (definition) {
          *definition = sample;
          *cursor = reader.cursor;
          return true;
        }
        break;
      }
      case 0x18: {
        const uint8_t* bytes = take_midi_data(&reader, &size);
        if (!bytes) return false;
        if (midi_size) {
          *payload = bytes;
          *midi_size = size;
          *midi_dump = false;
          *cursor = reader.cursor;
          return true;
        }
        break;
      }
      case 0x60: case 0x62: {
        const uint8_t* name = take_string(&reader);
        if (!name) return false;
        if (command == 0x60 && definition) {
          *payload = name;
          *definition = (ZMusicSampleDefinition){.record = name};
          *cursor = reader.cursor;
          return true;
        }
        if (command == 0x62 && midi_size) {
          *payload = name;
          *midi_size = reader.data + reader.cursor - name - 1;
          *midi_dump = true;
          *cursor = reader.cursor;
          return true;
        }
        break;
      }
      case 0x04: case 0x1b:
        if (import_voices) {
          if (!read_voice(&reader, command)) return false;
        } else if (!take(&reader, 1 + common_voice_size(&reader, command))) return false;
        break;
      case 0x05: if (!take(&reader, 2)) return false; break;
      case 0x15: if (!take(&reader, 1)) return false; break;
      case 0x42: if (!take(&reader, 5)) return false; break;
      case 0x4a: {
        const uint8_t* wave = take(&reader, 6);
        if (!wave || !take(&reader, 2u * be16(wave))) return false;
        break;
      }
      case 0x61: case 0x63: case 0x7f:
        if (!take_string(&reader)) return false;
        break;
      case 0x7e: break;
      default: return false;
    }
  }
  return false;
}

bool zmusic_next_pcm_record(const uint8_t* data, size_t length, size_t* cursor,
                            ZMusicSampleDefinition* definition, const uint8_t** list) {
  return next_common_reference(data, length, cursor, definition, list, NULL, NULL, false);
}

bool zmusic_next_sample_definition(size_t* cursor, ZMusicSampleDefinition* definition) {
  const uint8_t* list;
  while (zmusic_next_pcm_record(NULL, 0, cursor, definition, &list)) {
    if (!list) return true;
  }
  return false;
}

size_t zmusic_workspace_size(void) {
  return sizeof(ZMusicWorkspace);
}

static bool read_track_table(Reader* reader, unsigned* count, size_t starts[MAX_TRACKS]) {
  const uint8_t* count_bytes = take(reader, 2);
  if (!count_bytes) return false;
  *count = be16(count_bytes);
  const size_t table_start = reader->cursor;
  if (*count > MAX_TRACKS || !take(reader, *count * 6)) return false;
  for (unsigned i = 0; i < *count; ++i) {
    const size_t offset_base = table_start + i * 6 + 4;
    const uint32_t offset = be32(reader->data + offset_base - 4);
    if (offset >= reader->end - offset_base || offset_base + offset < reader->cursor)
      return false;
    starts[i] = offset_base + offset;
  }
  return true;
}

static size_t track_end(const size_t* starts, unsigned count, unsigned track, size_t end) {
  for (unsigned i = 0; i < count; ++i) {
    if (starts[i] > starts[track] && starts[i] < end) end = starts[i];
  }
  return end;
}

static bool read_track_midi(Reader reader, bool* midi_events);

static bool valid_sound_effect(const uint8_t* data, size_t size, const size_t* starts,
                               unsigned count);

ZMusicLoadResult zmusic_load(const uint8_t* data, size_t size, ZMusicOutput callbacks,
                            void* workspace, size_t workspace_size) {
  return zmusic_load_with_bank(data, size, callbacks, workspace, workspace_size, NULL, 0);
}

ZMusicLoadResult zmusic_load_with_bank(const uint8_t* data, size_t size, ZMusicOutput callbacks,
                                       void* workspace, size_t workspace_size,
                                       const uint8_t* bank, size_t bank_size) {
  track_count = 0;
  common_end = 0;
  command_failed = false;
  song_comment = NULL;
  song_comment_length = 0;
  uses_midi = has_midi_output = false;
  midi_output = NULL;
  midi_devices_found = 0;
  zpd_name = NULL;
  zpd_name_length = 0;
  sample_files = NULL;
  pcm_output = NULL;
  pcm_volume = NULL;
  pcm_playing = NULL;
  pcm_effect_mode = 4;
  pcm_effect_pan = 3;
  pcm_effect_protected = false;
  memset(pcm_owner, 0, sizeof(pcm_owner));
  memset(voice_owner, 0, sizeof(voice_owner));
  memset(key_owner, 0, sizeof(key_owner));
  if (!data || !callbacks.write_opm || !workspace ||
      workspace_size < zmusic_workspace_size() ||
      (uintptr_t)workspace % _Alignof(ZMusicWorkspace) != 0) {
    return ZMUSIC_INVALID;
  }
  ZMusicWorkspace* work = workspace;
  tracks = work->tracks;
  voices = work->voices;
  waves = work->waves;
  sample_files = work->sample_files;
  memset(waves, 0, sizeof(work->waves));
  for (unsigned key = 0; key < ZMUSIC_ZPD_SAMPLES; ++key) sample_files[key] = NULL;
  const bool has_header = zmusic_has_zmd_header(data, size);
  Reader reader = {data, has_header ? 8 : 0, size};
  // 効果音データを単体で開いた場合も、未定義の音色番号には既定音色を使う。
  for (unsigned i = 0; i < MAX_VOICES; ++i) memcpy(voices[i], default_voice, VOICE_SIZE);
  // Import only FM voices before applying the song's own common commands.
  if (has_header && bank) {
    size_t cursor = 0;
    const uint8_t* unused;
    next_common_reference(bank, bank_size, &cursor, NULL, &unused, NULL, NULL, true);
  }
  tempo_base = 78125;  // 4 MHz、全音符192 tick
  whole_note_ticks = 192;
  explicit_tempo = false;
  timer_value = 0;
  set_tempo(120);
  const uint8_t* comment = NULL;
  size_t comment_length = 0;
  bool has_voices = false;
  bool has_samples = false;
  if (has_header && !read_common_commands(&reader, &comment, &comment_length, &has_voices,
                                          &has_samples))
    return ZMUSIC_INVALID;
  unsigned count;
  size_t starts[MAX_TRACKS];
  if (!read_track_table(&reader, &count, starts) ||
      (!has_header && !valid_sound_effect(data, size, starts, count))) return ZMUSIC_INVALID;
  const size_t table_start = reader.cursor - count * 6;
  if (has_header) common_end = table_start - 2;

  song = data;
  song_comment = comment;
  song_comment_length = comment_length;
  output = callbacks;
  bool has_fm = false;
  bool timing_only = has_header && count != 0;
  unsigned next_pcm = 0;
  for (unsigned i = 0; i < count; ++i) {
    const uint8_t* channel_word = data + table_start + i * 6 + 4;
    uint8_t channel = channel_word[1];
    if (channel > 31) continue;
    bool midi_events = is_midi_channel(channel);
    const size_t end = track_end(starts, count, i, size);
    timing_only &= read_track_midi((Reader){data, starts[i], end}, &midi_events);
    if (midi_events) uses_midi = has_midi_output = true;
    has_fm |= channel < FM_CHANNELS;
    if (channel >= 25) {
      next_pcm = channel - 24 + 1;
    } else if (channel == FM_CHANNELS) {
      if (channel_word[0] & 0x80) next_pcm = 0;
      if (next_pcm >= 8) next_pcm = 0;
      if (next_pcm) channel = 24 + next_pcm;
      ++next_pcm;
    }
    Track* track = &tracks[track_count++];
    memset(track, 0, sizeof(*track));
    track->number = i;
    track->channel = channel;
    track->midi_events = midi_events;
    track->start = track->pc = starts[i];
    track->end = end;
    track->active = true;
    track->pan = 3;
    track->pan_position = 64;
    track->velocity = 127;
    track->saved_velocity = 0xff;
    // Z-MUSIC v2 の PCM8 初期音量は 0x38 の減衰で、ゲイン番号 8 (等倍)。
    track->attenuation = channel < FM_CHANNELS ? 0x15 : is_midi_channel(channel) ? 0x40 : 0x38;
    track->midi_maker = 0x41;
    track->midi_device = 0x10;
    track->midi_model = 0x16;
    track->midi_arcc = 11;
    track->midi_arcc_reset = track->midi_arcc_base = 127;
    track->midi_mod_mode = track->midi_arcc_mode = -1;
    track->pcm_mode = 4;
    memset(track->aftertouch, 0xff, sizeof(track->aftertouch));
    track->aftertouch_level = 0xff;
    track->modulation_wave = track->am_wave = 2;  // 三角波
    track->modulation_speed = 3;
    track->am_speed = 6;
    track->am_mask = carriers[voices[0][0] & 7];
  }
  if (count == 0) {
    if (has_voices) return ZMUSIC_VOICE_BANK;
    if (zpd_name || has_samples) return ZMUSIC_PCM_BANK;
    return ZMUSIC_CONTROL_DATA;
  }
  if (timing_only) return ZMUSIC_TIMING_DATA;
  return has_fm ? ZMUSIC_READY : ZMUSIC_NO_FM;
}

const uint8_t* zmusic_comment(size_t* length) {
  *length = song_comment_length;
  return song_comment;
}

bool zmusic_has_midi_output(void) {
  return has_midi_output;
}

void zmusic_enable_midi(ZMusicMidiOutput callback) {
  midi_output = callback;
}

static void send_midi(const Track* track, uint8_t status, uint8_t a, uint8_t b) {
  if (!midi_output) return;
  const uint8_t message[] = {status | (track->channel - MIDI_FIRST), a & 127, b & 127};
  midi_output(message, status == 0xc0 || status == 0xd0 ? 2 : 3);
}

static void midi_control(const Track* track, uint8_t number, uint8_t value) {
  send_midi(track, 0xb0, number, value);
}

static void write_midi_volume(const Track* track) {
  unsigned volume = 127 - track->attenuation;
  if (track->fade_direction) volume = (volume * track->fade_gain) >> 7;
  midi_control(track, 7, volume);
}

static void midi_bend_range(const Track* track, uint8_t range) {
  midi_control(track, 101, 0);
  midi_control(track, 100, 0);
  midi_control(track, 6, range);
}

void zmusic_send_midi_setup(ZMusicMidiDump send_dump) {
  if (!midi_output) return;
  size_t cursor = 0, size;
  bool dump;
  const uint8_t* data;
  while (next_common_reference(NULL, 0, &cursor, NULL, &data, &size, &dump, false)) {
    if (dump) {
      if (send_dump && size) send_dump(data, size);
    } else if (size) {
      midi_output(data, size);
    }
  }
  uint16_t initialized = 0;
  for (unsigned i = 0; i < track_count; ++i) {
    const Track* track = &tracks[i];
    if (!is_midi_channel(track->channel)) continue;
    const unsigned bit = 1u << (track->channel - MIDI_FIRST);
    if (initialized & bit) continue;
    initialized |= bit;
    midi_control(track, 121, 0);
    midi_bend_range(track, 12);
    midi_control(track, 7, 127 - track->attenuation);
    midi_control(track, 10, track->pan_position);
    midi_control(track, 1, 0);
    midi_control(track, 64, 0);
    send_midi(track, 0xe0, 0, 64);
  }
}

bool zmusic_midi_is_la_only(void) {
  return uses_midi && midi_is_la_only(midi_devices_found);
}

const char* zmusic_midi_device_name(unsigned index) {
  return uses_midi ? midi_device_name(midi_devices_found, index) : NULL;
}

const uint8_t* zmusic_zpd_name(size_t* length) {
  *length = zpd_name_length;
  return zpd_name;
}

const uint8_t* zmusic_sample_file(unsigned key) {
  return sample_files && key < ZMUSIC_ZPD_SAMPLES ? sample_files[key] : NULL;
}

bool zmusic_enable_pcm(ZMusicPcmOutput callback, ZMusicPcmVolume set_volume,
                       ZMusicPcmPlaying is_playing) {
  pcm_output = callback;
  pcm_volume = set_volume;
  pcm_playing = is_playing;
  return callback && zmusic_has_pcm_track();
}

bool zmusic_has_pcm_track(void) {
  for (unsigned i = 0; i < track_count; ++i) {
    if (is_pcm_channel(tracks[i].channel)) return true;
  }
  return false;
}

bool zmusic_read_zpd(const uint8_t* data, size_t size, ZMusicPcmSample* samples) {
  if (!data || !samples || size < 10 || memcmp(data, "\x10" "ZmAdpCm", 8) != 0)
    return false;
  memset(samples, 0, ZMUSIC_ZPD_SAMPLES * sizeof(*samples));
  size_t first_sample = size;
  bool invalid_entry = false;
  Reader reader = {data, 8, size};
  for (;;) {
    const uint8_t* id_bytes = take(&reader, 2);
    if (!id_bytes) return false;
    const unsigned id = be16(id_bytes);
    if (id == 0xffff) return reader.cursor <= first_sample && (!invalid_entry || first_sample < size);
    const uint8_t* entry = take(&reader, 8);
    if (!entry || id >= ZMUSIC_ZPD_SAMPLES || reader.cursor > first_sample) return false;
    const size_t base = reader.cursor - 4;
    const uint32_t offset = be32(entry);
    const uint32_t length = be32(entry + 4);
    // ファイル外を参照するキーを無効化し、同じバンクの有効なキーは使えるようにする。
    if (offset > size - base || length > size - base - offset) {
      samples[id] = (ZMusicPcmSample){0};
      invalid_entry = true;
      continue;
    }
    if (!length) continue;
    const size_t start = base + offset;
    if (start < reader.cursor) return false;
    if (start < first_sample) first_sample = start;
    samples[id] = (ZMusicPcmSample){start, length};
  }
}

static unsigned command_args(uint8_t command) {
  if (command <= 0x80) return 2;
  switch (command) {
    case 0x82: case 0x83: case 0x84: case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xbf:
    case 0xf0:
      return 0;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6: case 0xa7:
    case 0xa9: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf: case 0xb6:
    case 0xb4: case 0xb7: case 0xb8: case 0xb9: case 0xbb: case 0xbc: case 0xbd: case 0xbe:
    case 0xc0: case 0xc7: case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce:
    case 0xd9: case 0xda: case 0xdb:
    case 0xa8: case 0xc5:
      return 1;
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: case 0x98:
    case 0x9b: case 0x9c: case 0xb5: case 0xc1: case 0xc2: case 0xc4: case 0xd0:
    case 0xd5: case 0xd7: case 0xd8:
    case 0x99: case 0xd3: case 0xe6: case 0xf1: case 0xf2: case 0xfc: case 0xfd:
      return 2;
    case 0x9a: case 0xc3: case 0xeb: case 0xed:
      return 3;
    case 0xd1: case 0xd2: case 0xd6: case 0xe8:
      return 4;
    case 0xfe: return 5;
    case 0xba: case 0xe3: case 0xe5: return 8;
    case 0xef: return 9;
    case 0xe0: case 0xe1: return 11;
    case 0xe2: return 13;
    case 0xee: return 17;
    default: return UINT_MAX;
  }
}

static const uint8_t* take_track_args(Reader* reader, uint8_t command, size_t* length) {
  if (command == 0xec) {
    size_t size;
    const uint8_t* data = take_midi_data(reader, &size);
    if (data && length) *length = size;
    return data;
  }
  size_t count = command_args(command);
  if (command == 0xea) {
    const uint8_t* start = reader->data + reader->cursor;
    const uint8_t* end = memchr(start, 0xff, reader->end - reader->cursor);
    if (!end) return NULL;
    count = end - start + 1;
  }
  if (length) *length = count;
  return take(reader, count);
}

static bool read_track_midi(Reader reader, bool* midi_events) {
  bool timing_only = true;
  while (reader.cursor < reader.end) {
    const uint8_t command = *take(&reader, 1);
    if (command == 0xff) return timing_only;
    size_t length;
    const uint8_t* args = take_track_args(&reader, command, &length);
    if (!args) return false;
    timing_only &= command == 0x80 || command == 0xd0 ||
                   (command == 0xfe && args[0] == 0x80) ||
                   (command >= 0x90 && command <= 0x95) ||
                   (command >= 0xc0 && command <= 0xc4) ||
                   (command >= 0xf0 && command <= 0xf2);
    if (command == 0xec) {
      read_midi_data(args, length);
      if (length) *midi_events = true;
    } else if (command == 0xeb) {
      uses_midi = true;
      midi_read_model(&midi_devices_found, args[0], args[2]);
    } else if (command == 0xea || (command == 0xa3 && is_midi_channel(args[0]))) {
      *midi_events = true;
    }
  }
  return false;
}

static bool valid_sound_effect(const uint8_t* data, size_t size, const size_t* starts,
                               unsigned count) {
  if (count == 0) return false;
  for (unsigned i = 0; i < count; ++i) {
    const uint16_t channel_word = be16(data + 6 + i * 6);
    if (channel_word & 0x7fe0) return false;
    Reader reader = {data, starts[i], track_end(starts, count, i, size)};
    // 効果音データには識別子がないため、全トラックの終端を検証する。
    const uint8_t* command;
    do {
      command = take(&reader, 1);
      if (!command) return false;
      if (*command != 0xff && !take_track_args(&reader, *command, NULL)) return false;
    } while (*command != 0xff);
    if (reader.cursor != reader.end &&
        (reader.end - reader.cursor != 1 ||
         (data[reader.cursor] != 0 && data[reader.cursor] != 0xff))) return false;
  }
  return true;
}

bool zmusic_is_zmd2_file(const uint8_t* data, size_t size) {
  if (zmusic_has_zmd_header(data, size)) return true;
  if (!data) return false;
  Reader reader = {data, 0, size};
  unsigned count;
  size_t starts[MAX_TRACKS];
  return read_track_table(&reader, &count, starts) && valid_sound_effect(data, size, starts, count);
}

static bool plan_track_adpcm(const Track* track, bool* samples, bool* uses_linear_pcm) {
  Reader reader = {song, track->start, track->end};
  bool pcm_track = is_pcm_channel(track->channel);
  bool adpcm = true, changed = false, branching = false, played = false;
  unsigned bank = 0;
  while (reader.cursor < reader.end) {
    const uint8_t command = reader.data[reader.cursor++];
    if (command == 0xff) return !branching || (!changed && reader.cursor == reader.end);
    const uint8_t* args = take_track_args(&reader, command, NULL);
    if (!args) return false;
    if (command == 0xa2 || (command == 0xa9 && pcm_track)) {
      const uint8_t mode = args[0];
      const bool next_adpcm = mode <= 4 || mode == 7 || mode == 10;
      *uses_linear_pcm |= !next_adpcm;
      changed |= (branching || played) && adpcm != next_adpcm;
      adpcm = next_adpcm;
    } else if (command == 0xa3) {
      const bool next_pcm = is_pcm_channel(args[0]);
      changed |= pcm_track != next_pcm;
      pcm_track = next_pcm;
    } else if (pcm_track && (command == 0xa0 || command == 0xa1)) {
      if (args[0] < 1 || args[0] > 4) return false;
      changed |= (branching || played) && bank != args[0] - 1u;
      bank = args[0] - 1;
    } else if (command == 0xc0 || (command >= 0xc1 && command <= 0xc4) ||
               command == 0xf1 || command == 0xf2) {
      branching = true;
    } else {
      unsigned sample = ZMUSIC_ZPD_SAMPLES;
      if (command == 0x9b) sample = be16(args);
      if (pcm_track) {
        if (command < 0x80) sample = bank * 128 + command;
        if ((command == 0xfe || command == 0xe0 || command == 0xad || command == 0xcd) &&
            args[0] < 128) sample = bank * 128 + args[0];
      }
      if (sample < ZMUSIC_ZPD_SAMPLES) {
        played = true;
        if (adpcm || command == 0x9b) samples[sample] = true;
      }
    }
  }
  return false;
}

void zmusic_plan_adpcm(bool samples[ZMUSIC_ZPD_SAMPLES]) {
  memset(samples, 0, ZMUSIC_ZPD_SAMPLES * sizeof(*samples));
  bool uses_linear_pcm = false;
  bool uncertain = false;
  for (unsigned i = 0; i < track_count; ++i) {
    if (!plan_track_adpcm(&tracks[i], samples, &uses_linear_pcm)) uncertain = true;
  }
  // 通常のZPDは一度で展開して曲間で共有する。形式の変わる分岐で判定できない場合も
  // 原データを残したままADPCM側を用意し、再生時の@Fで読み分ける。
  if (uncertain || !uses_linear_pcm) {
    for (unsigned i = 0; i < ZMUSIC_ZPD_SAMPLES; ++i) samples[i] = true;
  }
}

static void write_pan(const Track* track) {
  if (is_midi_channel(track->channel)) {
    midi_control(track, track->pan ? 10 : 7, track->pan ? track->pan_position : 0);
    return;
  }
  if (track->channel >= FM_CHANNELS) return;
  if (voice_owner[track->channel] && voice_owner[track->channel] != track) return;
  output.write_opm(0x20 + track->channel, (track->pan << 6) | track->feedback_algorithm);
}

static void set_pan_position(Track* track, uint8_t command, uint8_t value) {
  int position = value;
  if (command == 0xc8) position = track->pan_position + value;
  if (command == 0xc9) position = track->pan_position - value;
  track->pan_position = clamp(position, 0, 127);
  track->pan = track->pan_position <= 31 ? 1 : track->pan_position <= 95 ? 3 : 2;
  write_pan(track);
}

static void write_channel_levels(const Track* track, uint8_t channel, uint8_t mask) {
  const uint8_t carrier_mask = carriers[track->feedback_algorithm & 7];
  int attenuation = track->aftertouch_level == 0xff ? track->attenuation :
                                                     127 - track->aftertouch_level;
  if (track->fade_direction) {
    attenuation = 127 - ((127 - attenuation) * track->fade_gain >> 7);
  }
  for (unsigned slot = 0; slot < 4; ++slot) {
    const unsigned op = slot_operator[slot];
    const unsigned bit = 1u << op;
    if (!(mask & bit)) continue;
    int level = track->levels[op];
    if (carrier_mask & bit) {
      level += clamp(attenuation - ((track->am_mask & bit) ? track->am_level : 0), 0, 127);
    } else if (track->am_mask & bit) {
      level -= track->am_level;
    }
    output.write_opm(0x60 + 8 * slot + channel, clamp(level, 0, 127));
  }
}

static void write_volume_mask(const Track* track, uint8_t mask) {
  if (!mask || track->channel >= FM_CHANNELS) return;
  if (voice_owner[track->channel] == track) write_channel_levels(track, track->channel, mask);
  for (unsigned i = 1; i < track->chord_next; ++i) {
    const uint8_t channel = track->channel + i;
    if (voice_owner[channel] == track) write_channel_levels(track, channel, mask);
  }
}

static void write_volume(const Track* track) {
  write_volume_mask(track, 0x0f);
}

static void write_voice(Track* track, uint8_t channel, bool set_lfo) {
  const uint8_t* voice = track->voice;
  voice_owner[channel] = track;
  // 原版の init_rr。前の音のリリース中に新しい音色の TL が効くのを防ぐ。
  for (unsigned slot = 0; slot < 32; slot += 8)
    output.write_opm(0xe0 + slot + channel, 0xff);
  output.write_opm(0x20 + channel, (track->pan << 6) | track->feedback_algorithm);
  if (set_lfo) {
    output.write_opm(0x38 + channel, ((voice[7] & 7) << 4) | (voice[8] & 3));
    output.write_opm(0x18, voice[4]);
    output.write_opm(0x19, (voice[5] & 127) | 0x80);
    output.write_opm(0x19, voice[6] & 127);
    output.write_opm(0x1b, voice[2] & 3);
  }
  // OP_parameters ????????? OP1, OP3, OP2, OP4 ??????
  uint8_t params[5][4];
  for (unsigned slot = 0; slot < 4; ++slot) {
    const uint8_t* p = voice + 11 + slot_operator[slot] * 11;
    params[0][slot] = ((p[8] & 7) << 4) | (p[7] & 15);
    params[1][slot] = ((p[6] & 3) << 6) | (p[0] & 31);
    params[2][slot] = ((p[10] & 1) << 7) | (p[1] & 31);
    params[3][slot] = ((p[9] & 3) << 6) | (p[2] & 31);
    params[4][slot] = ((p[4] & 15) << 4) | (p[3] & 15);
  }
  static const uint8_t bases[] = {0x40, 0x80, 0xa0, 0xc0, 0xe0};
  for (unsigned group = 0; group < 5; ++group) {
    for (unsigned slot = 0; slot < 4; ++slot)
      output.write_opm(bases[group] + 8 * slot + channel, params[group][slot]);
    if (group == 0) write_channel_levels(track, channel, 0x0f);
  }
}

static void load_voice(Track* track, const uint8_t* voice, bool copy_pan_and_lfo) {
  if (track->channel >= FM_CHANNELS) return;
  track->has_voice = true;
  track->voice = voice;
  track->feedback_algorithm = voice[0] & 63;
  track->operators = voice[1] & 15;
  if (copy_pan_and_lfo) {
    track->pan = voice[9] & 3;
    track->sync_lfo = voice[3] != 0;
  }
  for (unsigned op = 0; op < 4; ++op) {
    track->levels[op] = voice[11 + op * 11 + 5] & 127;
  }
  write_voice(track, track->channel, copy_pan_and_lfo);
}

static void release_channel(Track* track, uint8_t channel) {
  if (key_owner[channel] != track) return;
  output.write_opm(0x08, channel);
  if (output.set_note) output.set_note(channel, -1);
  key_owner[channel] = NULL;
}

static void release_chord(Track* track) {
  for (unsigned i = 1; i < track->chord_next; ++i) release_channel(track, track->channel + i);
  track->chord_next = track->chord_count = 0;
}

static unsigned pcm_channel(const Track* track) {
  return track->channel == FM_CHANNELS ? 0 : track->channel - 24;
}

static uint8_t pcm_volume_index(const Track* track) {
  unsigned volume = 127 - track->attenuation;
  if (track->fade_direction) volume = (volume * track->fade_gain) >> 7;
  return volume >> 3;
}

static void update_pcm_volume(const Track* track) {
  const unsigned channel = pcm_channel(track);
  if (pcm_volume && pcm_owner[channel] == track)
    pcm_volume(channel, pcm_volume_index(track));
}

static void start_fade(Track* track, int speed, uint8_t fm_fade_in_gain) {
  track->fade_direction = speed > 0 ? -1 : speed < 0 ? 1 : 0;
  track->fade_speed = speed < 0 ? -speed : speed;
  track->fade_fraction = 0;
  if (is_midi_channel(track->channel)) {
    track->fade_gain = speed < 0 ? 0 : 127;
  } else if (is_pcm_channel(track->channel)) {
    track->fade_gain = speed < 0 ? 0 : 127;
    update_pcm_volume(track);
  } else {
    track->fade_gain = speed < 0 ? fm_fade_in_gain : 127;
    if (speed <= 0 && track->has_voice) write_volume(track);
  }
}

static void set_attenuation(Track* track, uint8_t attenuation) {
  track->attenuation = attenuation;
  if (is_midi_channel(track->channel)) {
    for (unsigned i = 0; i < track_count; ++i) {
      if (tracks[i].channel == track->channel) tracks[i].attenuation = attenuation;
    }
    write_midi_volume(track);
  } else if (is_pcm_channel(track->channel)) {
    if (track->gate) update_pcm_volume(track);
  } else if (!track->has_voice && !voice_owner[track->channel]) {
    // ???????????? do_volume ? OP4 ???????
    output.write_opm(0x78 + track->channel, attenuation);
  } else if (track->has_voice && !track->zero_length_chord &&
             !(track->am_enabled && track->fm_pitch_active)) {
    write_volume_mask(track, carriers[track->feedback_algorithm & 7]);
  }
}

static void write_midi_arcc(Track* track, uint8_t value) {
  if (track->midi_arcc == 7) set_attenuation(track, 127 - (value & 127));
  else midi_control(track, track->midi_arcc, value);
}

static void apply_velocity(Track* track) {
  if (!is_midi_channel(track->channel)) set_attenuation(track, 127 - track->velocity);
}

static void midi_note_off(Track* track, uint8_t note, uint8_t velocity) {
  send_midi(track, 0x80, note, velocity);
  for (unsigned i = 0; i < track->midi_note_count; ++i) {
    if (track->midi_notes[i] != note) continue;
    --track->midi_note_count;
    memmove(track->midi_notes + i, track->midi_notes + i + 1, track->midi_note_count - i);
    break;
  }
  track->key_on = track->midi_note_count != 0;
}

static void midi_note_on(Track* track, uint8_t note, uint8_t velocity) {
  for (unsigned i = 0; i < track->midi_note_count; ++i) {
    if (track->midi_notes[i] == note) {
      send_midi(track, 0x90, note, velocity);
      return;
    }
  }
  if (track->midi_note_count == sizeof(track->midi_notes))
    midi_note_off(track, track->midi_notes[0], 0);
  send_midi(track, 0x90, note, velocity);
  track->midi_notes[track->midi_note_count++] = note;
  track->key_on = true;
}

static void release_pcm(unsigned channel) {
  if (!pcm_owner[channel]) return;
  pcm_output(channel, -1, 0, 0, 0);
  pcm_owner[channel] = NULL;
}

static void start_pcm(Track* track, unsigned channel, unsigned sample, uint8_t mode,
                      uint8_t volume, uint8_t pan, bool tied) {
  if (!pcm_output) return;
  if (tied && pcm_owner[channel] == track && pcm_id[channel] == sample) return;
  release_pcm(channel);
  if (sample >= ZMUSIC_ZPD_SAMPLES) return;
  if (pcm_output(channel, sample, mode, volume, pan)) {
    pcm_owner[channel] = track;
    pcm_id[channel] = sample;
  }
}

static void key_off(Track* track) {
  if (is_midi_channel(track->channel)) {
    for (unsigned i = 0; i < track->midi_note_count; ++i)
      send_midi(track, 0x80, track->midi_notes[i], 0);
    track->midi_note_count = 0;
    track->chord_next = track->chord_count = 0;
    track->key_on = false;
    track->zero_length_chord = false;
    return;
  }
  if (is_pcm_channel(track->channel)) {
    const unsigned channel = pcm_channel(track);
    if (pcm_owner[channel] == track) release_pcm(channel);
    return;
  }
  for (unsigned channel = track->channel; channel < FM_CHANNELS; ++channel)
    release_channel(track, channel);
  track->chord_next = track->chord_count = 0;
  track->zero_length_chord = false;
  track->key_on = false;
}

static void write_channel_pitch(const Track* track, uint8_t channel, unsigned key, int offset) {
  // ZMDのノート15がYM2151のKC=0。原版と同じ4MHz補正をKFに加える。
  const int pitch = clamp((int)key * 64 + 5 + track->detune + offset, 0, 128 * 64 - 1);
  int note = pitch / 64;
  // 原版の key_code_tbl は範囲外の音名も両端のオクターブに割り当てる。
  while (note < 15) note += 12;
  while (note > 110) note -= 12;
  note -= 15;
  output.write_opm(0x30 + channel, (pitch & 63) << 2);
  output.write_opm(0x28 + channel, (note / 12) * 16 + key_codes[note % 12]);
}

static void write_pitch(Track* track, int modulation) {
  if (is_midi_channel(track->channel)) {
    const int pitch = clamp(track->detune + track->midi_tie_pitch + track->slide_pitch + modulation,
                            -8192, 8191);
    if (pitch != track->midi_pitch) {
      const unsigned value = pitch + 8192;
      send_midi(track, 0xe0, value & 127, value >> 7);
      track->midi_pitch = pitch;
    }
    return;
  }
  const int offset = track->slide_pitch + modulation;
  if (!track->damper) {
    write_channel_pitch(track, track->channel, track->note, offset);
    return;
  }
  for (unsigned channel = track->channel; channel < FM_CHANNELS; ++channel) {
    if (key_owner[channel] == track) write_channel_pitch(track, channel, key_notes[channel], offset);
  }
}

static void write_midi_modulation(Track* track, uint8_t value) {
  value &= 127;
  if (value == track->midi_modulation) return;
  midi_control(track, 1, value);
  track->midi_modulation = value;
}

static void apply_aftertouch(Track* track) {
  const uint8_t level = track->aftertouch[track->aftertouch_index++];
  if (level == 0xff) return;
  track->aftertouch_level = level;
  if (is_midi_channel(track->channel)) send_midi(track, 0xd0, level, 0);
  else write_volume(track);
}

static int pitch_sequence_depth(const PitchSequence* sequence) {
  return signed_word(sequence->data + 1 + sequence->index * 2);
}

static unsigned pitch_fraction(int depth, unsigned speed) {
  const unsigned remainder = (depth < 0 ? -depth : depth) % speed;
  return (remainder * 256 + speed - 1) / speed;
}

static void set_pitch_sequence_depth(Track* track, int depth, bool first) {
  PitchSequence* sequence = &track->pitch_sequence;
  const bool triangle = track->modulation_wave == 2;
  const unsigned speed = track->modulation_speed * (triangle ? 1u : 2u);
  sequence->wave_ticks = speed;
  sequence->chain = depth == 0;
  if (track->modulation_wave == 1) {
    sequence->level = depth;
    return;
  }

  sequence->step = depth / (int)speed;
  sequence->fraction = pitch_fraction(depth, speed);
  sequence->remainder = 0;
  sequence->direction = (first ? sequence->step : depth) < 0 ? -1 : 1;
}

static void start_pitch_sequence(Track* track) {
  PitchSequence* sequence = &track->pitch_sequence;
  sequence->pending = false;
  track->modulation_wait = 0;
  if (track->modulation_wave >= FIRST_USER_WAVE) {
    track->modulation_phase = 0;
    sequence->interval = 0;  // 原版は波形メモリを選ぶと1/8モードを解除する。
    return;
  }
  sequence->interval = sequence->wait = track->step >> 3;
  sequence->index = 0;
  if (sequence->data[0] & 1) {
    sequence->level = 0;
    set_pitch_sequence_depth(track, pitch_sequence_depth(sequence), true);
  }
}

static void connect_pitch_sequence(Track* track) {
  PitchSequence* sequence = &track->pitch_sequence;
  const int depth = pitch_sequence_depth(sequence);
  bool ready = sequence->chain == 1;
  if (!ready) {
    switch (track->modulation_wave) {
      case 0: ready = sequence->level == 0; break;
      case 1:
        ready = sequence->wave_ticks == 2u * track->modulation_speed &&
                (sequence->level < 0) == (depth < 0);
        break;
      case 2: ready = sequence->level == 0 && (sequence->direction < 0) == (depth < 0); break;
      case 3: ready = sequence->wave_ticks == 0; break;
    }
  }
  if (ready) set_pitch_sequence_depth(track, depth, false);
  else sequence->chain = -1;
}

static int advance_pitch_sequence(Track* track) {
  PitchSequence* sequence = &track->pitch_sequence;
  if (sequence->interval) {
    bool next_segment = --sequence->wait == 0;
    if (next_segment) {
      sequence->wait = sequence->interval;
      if (++sequence->index >= 8) {
        sequence->interval = 0;
        next_segment = false;
      }
    }
    if (sequence->interval && (next_segment || sequence->chain < 0) &&
        (sequence->data[0] & (1u << sequence->index))) connect_pitch_sequence(track);
  }

  const unsigned wave = track->modulation_wave;
  if (wave == 3 && !sequence->wave_ticks) return sequence->level;
  if (wave != 1) {
    const unsigned fraction = sequence->remainder + sequence->fraction;
    sequence->level += sequence->step;
    if (fraction >= 256) sequence->level += sequence->direction;
    sequence->remainder = fraction & 255;
  }
  const int level = sequence->level;
  if (sequence->wave_ticks && --sequence->wave_ticks == 0) {
    if (wave == 0 || wave == 1) {
      sequence->level = -sequence->level;
      sequence->wave_ticks = track->modulation_speed * (wave == 0 ? 4u : 2u);
    } else if (wave == 2) {
      sequence->step = -sequence->step;
      sequence->direction = -sequence->direction;
      sequence->wave_ticks = 2u * track->modulation_speed;
    }
    sequence->remainder = 0;
  }
  return level;
}

static void start_held_note(Track* track, uint8_t note, bool tied, bool steal) {
  unsigned channel = FM_CHANNELS;
  unsigned available = FM_CHANNELS;
  for (unsigned i = track->channel; i < FM_CHANNELS; ++i) {
    if (key_owner[i] != track) {
      if (available == FM_CHANNELS) available = i;
    } else if (key_notes[i] == note) {
      if (tied) return;
      channel = i;
      break;
    }
  }
  if (channel == FM_CHANNELS) channel = available;
  if (channel == FM_CHANNELS) {
    if (!steal) return;
    channel = track->channel + track->damper_next;
    track->damper_next = channel + 1 == FM_CHANNELS ? 0 : track->damper_next + 1;
  }
  if (!track->has_voice) load_voice(track, voices[0], false);
  if (key_owner[channel]) release_channel(key_owner[channel], channel);
  if (voice_owner[channel] != track) write_voice(track, channel, false);
  else write_channel_levels(track, channel, 0x0f);
  write_channel_pitch(track, channel, note, track->slide_pitch);
  output.write_opm(0x08, channel | (track->operators << 3));
  if (output.set_note) output.set_note(channel, note);
  key_owner[channel] = track;
  key_notes[channel] = note;
  if (channel == track->channel) {
    track->key_on = true;
    track->note = note;
  }
}

static unsigned am_period(const Track* track) {
  return track->am_speed * (track->am_wave == 0 || track->am_wave == 3 ? 4u : 2u);
}

static void set_am_depth(Track* track, unsigned value) {
  AmplitudeSequence* sequence = &track->am_sequence;
  const int depth = value < 128 ? value : (int)value - 256;
  if (!depth) return;
  const int period = am_period(track);
  const unsigned magnitude = depth < 0 ? -depth : depth;
  sequence->depth = depth;
  sequence->level = depth < 0 ? depth : 0;
  sequence->direction = depth < 0 ? -1 : 1;
  sequence->step = track->am_wave == 1 ? depth : depth / period;
  sequence->increment = ((magnitude % period) * 256u + period - 1) / period;
  sequence->remainder = 0;
  sequence->wave_ticks = period;
}

static bool midi_note_is_on(const Track* track, uint8_t note) {
  return memchr(track->midi_notes, note, track->midi_note_count) != NULL;
}

static uint8_t midi_note_velocity(const Track* track) {
  return track->aftertouch_level == 0xff ? track->velocity : track->aftertouch_level;
}

static void prepare_midi_notes(Track* track, const uint8_t* notes, unsigned count, bool tied,
                               bool keep_notes) {
  if (!keep_notes) {
    for (unsigned i = track->midi_note_count; i > 0; --i) {
      const uint8_t note = track->midi_notes[i - 1];
      if (tied && memchr(notes, note, count)) continue;
      if (!track->suppress_key_off) midi_note_off(track, note, 0);
    }
  }
  if (!tied && !track->modulation_hold) {
    track->modulation_phase = 0;
    track->modulation_wait = track->modulation_delay;
    if (!track->modulation_enabled || track->modulation_delay) write_midi_modulation(track, 0);
  }
  if (track->modulation_enabled && track->pitch_sequence.data &&
      (track->pitch_sequence.pending || (!tied && !track->modulation_hold))) {
    if (track->midi_mod_mode < 0) {
      PitchSequence* sequence = &track->pitch_sequence;
      sequence->index = 0;
      sequence->interval = track->step / 8;
      if (!sequence->interval) sequence->interval = 1;
      sequence->wait = sequence->interval;
      sequence->pending = false;
      if (sequence->data[0] & 1) write_midi_modulation(track, sequence->data[2]);
    } else {
      start_pitch_sequence(track);
    }
  }
  if (!tied && !track->am_hold) {
    track->am_phase = 0;
    track->am_wait = track->am_delay;
    track->am_level = 0;
    if (track->midi_arcc_reset < 128 && track->am_enabled)
      write_midi_arcc(track, track->midi_arcc_reset);
  }
  if (track->am_enabled && track->am_sequence.data &&
      (track->am_sequence.pending || (!tied && !track->am_hold))) {
    track->am_sequence.index = 0;
    track->am_sequence.interval = track->step / 8;
    if (!track->am_sequence.interval) track->am_sequence.interval = 1;
    track->am_sequence.wait = track->am_sequence.interval;
    track->am_sequence.pending = false;
    if (track->am_sequence.mask & 1)
      write_midi_arcc(track, track->am_sequence.data[0]);
  }
  if (track->aftertouch_enabled && (!tied || track->aftertouch_pending)) {
    track->aftertouch_index = 1;
    track->aftertouch_step = track->step / 8;
    if (!track->aftertouch_step) track->aftertouch_step = 1;
    track->aftertouch_wait = track->aftertouch_step;
    track->aftertouch_pending = false;
    track->aftertouch_level = track->aftertouch[0];
  }
  track->midi_tie_pitch = 0;
  write_pitch(track, 0);
}

static void start_midi_note(Track* track, uint8_t note, bool tied, bool keep_notes) {
  if (tied && !keep_notes && track->midi_bend_tie && track->midi_note_count) {
    track->midi_tie_pitch = ((int)note - track->midi_notes[0]) * 683;
    write_pitch(track, 0);
    return;
  }
  prepare_midi_notes(track, &note, 1, tied, keep_notes);
  if (!tied || !midi_note_is_on(track, note)) midi_note_on(track, note, midi_note_velocity(track));
}

// Count the FM note-on tick as the first delay tick.
// Keep the encoded delay for bend slope calculations and subsequent notes.
static uint16_t fm_effect_wait(uint16_t delay) {
  return delay ? delay - 1 : 0;
}

static void start_note(Track* track, uint8_t note, bool tied) {
  if (track->channel >= FM_CHANNELS) return;
  if (track->zero_length_chord) {
    track->zero_length_chord = false;
    start_held_note(track, note, true, false);
    return;
  }
  if (track->damper) {
    start_held_note(track, note, tied, true);
    return;
  }
  Track* owner = key_owner[track->channel];
  if (owner != track) {
    if (owner) release_channel(owner, track->channel);
    tied = false;
  }
  if (!track->has_voice) load_voice(track, voices[0], false);
  else if (voice_owner[track->channel] != track) write_voice(track, track->channel, false);
  release_chord(track);
  if (!tied) {
    if (!track->suppress_key_off) key_off(track);
    // fm_pmod leaves the saved delay untouched while modulation is off.
    // A new depth on a tied note resumes that countdown (case_fm_tie).
    if (track->modulation_enabled && !track->modulation_hold) {
      track->modulation_phase = 0;
      track->modulation_wait = fm_effect_wait(track->modulation_delay);
    }
    if (!track->am_hold) {
      track->am_phase = 0;
      track->am_wait = fm_effect_wait(track->am_delay);
      if (track->am_enabled && !track->am_sequence.data && track->am_wave < FIRST_USER_WAVE) {
        set_am_depth(track, (uint8_t)track->am_depth);
        track->am_level = track->am_wait ? 0 : track->am_sequence.level;
      } else if (track->am_level) {
        track->am_level = 0;
        write_volume_mask(track, track->am_mask);
      }
    }
  }
  if (track->modulation_enabled && track->pitch_sequence.data) {
    if (track->pitch_sequence.pending || (!tied && !track->modulation_hold))
      start_pitch_sequence(track);
    else if (tied)
      track->pitch_sequence.wait = 0;
  }
  if (track->am_enabled && track->am_sequence.data &&
      (track->am_sequence.pending || (!tied && !track->am_hold))) {
    AmplitudeSequence* sequence = &track->am_sequence;
    sequence->index = 0;
    sequence->interval = track->step / 8;
    sequence->wait = sequence->interval;
    sequence->pending = false;
    sequence->chain = false;
    track->am_wait = track->am_wave >= FIRST_USER_WAVE ? track->am_speed : 0;
    if (sequence->mask & 1) {
      sequence->depth = sequence->level = 0;
      if (track->am_wave < FIRST_USER_WAVE) set_am_depth(track, sequence->data[0]);
    }
  }
  if (track->aftertouch_enabled && (!tied || track->aftertouch_pending)) {
    track->aftertouch_index = 0;
    track->aftertouch_step = track->step / 8;
    if (!track->aftertouch_step) track->aftertouch_step = 1;
    track->aftertouch_wait = track->aftertouch_step;
    track->aftertouch_pending = false;
    if (!tied && track->aftertouch[0] == 0xff && track->aftertouch_level != 0xff) {
      track->aftertouch_level = 0xff;
      write_volume(track);
    }
    apply_aftertouch(track);
  }
  // Preserve the current vibrato pitch across a same-note tie.
  const bool keep_pitch = tied && track->note == note &&
                          track->modulation_enabled && !track->pitch_sequence.data &&
                          !track->bend_slide;
  track->note = note;
  track->fm_pitch_active = true;
  track->fm_pmod_active = track->modulation_enabled;
  const int initial_modulation = track->modulation_enabled && track->pitch_sequence.data &&
                                 track->modulation_wave < FIRST_USER_WAVE ?
                                 track->pitch_sequence.level : 0;
  if (!keep_pitch) write_pitch(track, initial_modulation);
  if (!tied && track->am_enabled && !track->am_hold &&
      !track->am_sequence.data && track->am_wave < FIRST_USER_WAVE) {
    write_volume_mask(track, track->am_wait ? 0x0f : track->am_mask);
    track->reset_levels = false;
  }
  // ??? p_vset_flg?AM?????TL???????????????
  if (track->reset_levels) {
    write_volume(track);
    track->reset_levels = false;
  }
  if (!tied || !track->key_on) {
    output.write_opm(0x08, track->channel | (track->operators << 3));
    if (track->sync_lfo) {
      output.write_opm(0x01, 2);
      output.write_opm(0x01, 0);
    }
  }
  if (output.set_note) output.set_note(track->channel, note);
  key_owner[track->channel] = track;
  key_notes[track->channel] = note;
  track->key_on = true;
}

static void start_chord_voice(Track* track) {
  const unsigned index = track->chord_next++;
  const uint8_t key = track->chord_notes[index];
  if (is_midi_channel(track->channel)) {
    if (!midi_note_is_on(track, key)) midi_note_on(track, key, midi_note_velocity(track));
    return;
  }
  const uint8_t channel = track->channel + index;
  if (key_owner[channel]) release_channel(key_owner[channel], channel);
  write_voice(track, channel, false);
  write_channel_pitch(track, channel, key, 0);
  output.write_opm(0x08, channel | (track->operators << 3));
  if (output.set_note) output.set_note(channel, key);
  key_owner[channel] = track;
  key_notes[channel] = key;
}

static bool start_chord(Track* track, Reader* reader) {
  const uint8_t* args = take(reader, 13);
  if (!args) return false;
  const bool tied = track->key_on && track->gate;
  track->step = be16(args);
  track->gate = be16(args + 2);
  if (!track->step || args[5] >= 128) return false;
  if (is_pcm_channel(track->channel)) return true;

  track->slide_direction = 0;
  track->slide_pitch = 0;
  const bool midi = is_midi_channel(track->channel);
  if (!midi) start_note(track, args[5], tied);
  track->chord_count = 0;
  const unsigned limit = midi ? sizeof(track->chord_notes) : FM_CHANNELS - track->channel;
  for (unsigned i = 0; i < limit && args[5 + i] < 128; ++i) {
    track->chord_notes[track->chord_count++] = args[5 + i];
  }
  track->chord_next = 0;
  if (midi) prepare_midi_notes(track, track->chord_notes, track->chord_count, tied, false);
  if (midi) start_chord_voice(track);
  else track->chord_next = 1;
  track->chord_delay = track->chord_wait = tied ? 0 : args[4];
  if (!track->chord_wait) {
    while (track->chord_next < track->chord_count) start_chord_voice(track);
  }
  return true;
}

static int waveform_value(uint8_t number, uint32_t* phase, unsigned speed) {
  const Wave* wave = &waves[number - FIRST_USER_WAVE];
  if (!wave->samples) return 0;
  const unsigned last = wave->count - 1;
  unsigned index = *phase / speed;
  if (index > last) index = 2 * last - index;
  ++*phase;
  const unsigned end = wave->count * speed;
  if (wave->mode == 2 && wave->loop < last) {
    const unsigned length = end + (last - wave->loop) * speed;
    if (*phase == length) *phase = (wave->loop + 1) * speed;
  } else if (*phase >= end) {
    *phase = (wave->mode == 1 && wave->loop < wave->count ? wave->loop : last) * speed;
  }
  return signed_word(wave->samples + index * 2);
}

static void update_midi_modulation(Track* track) {
  if (track->modulation_wait) {
    --track->modulation_wait;
    return;
  }
  PitchSequence* sequence = &track->pitch_sequence;
  if (!sequence->data) {
    write_midi_modulation(track, (uint8_t)track->modulation_depth);
  } else if (sequence->wait && --sequence->wait == 0 && ++sequence->index < 8) {
    sequence->wait = sequence->interval;
    if (sequence->data[0] & (1u << sequence->index))
      write_midi_modulation(track, sequence->data[2 + sequence->index * 2]);
  }
}

static void update_pitch_effects(Track* track) {
  bool changed = false;
  if (track->slide_direction) {
    if (track->slide_delay) {
      --track->slide_delay;
    } else {
      const unsigned remainder = track->slide_remainder + track->slide_fraction;
      track->slide_pitch += track->slide_step;
      if (remainder >= 256) track->slide_pitch += track->slide_direction;
      track->slide_remainder = remainder & 255;
      changed = true;
    }
  }
  int modulation = 0;
  if (track->modulation_enabled && is_midi_channel(track->channel) && track->midi_mod_mode < 0) {
    update_midi_modulation(track);
  } else if (track->modulation_enabled && track->pitch_sequence.data) {
    if (track->modulation_wave >= FIRST_USER_WAVE) {
      modulation = -waveform_value(track->modulation_wave, &track->modulation_phase,
                                   track->modulation_speed);
    } else {
      modulation = advance_pitch_sequence(track);
    }
    changed = true;
  } else if (track->modulation_enabled && track->modulation_depth) {
    if (track->modulation_wait) {
      --track->modulation_wait;
    } else if (track->modulation_wave >= FIRST_USER_WAVE) {
      modulation = waveform_value(track->modulation_wave, &track->modulation_phase,
                                  track->modulation_speed);
      if (track->modulation_depth < 0) modulation = -modulation;
      changed = true;
    } else if ((track->modulation_wave == 1 || track->modulation_wave == 2) &&
               !is_midi_channel(track->channel)) {
      // calc_pmd / pmod_sankaku は折り返しごとに端数をリセットする。
      if (!track->modulation_phase) {
        track->pitch_sequence.level = 0;
        set_pitch_sequence_depth(track, track->modulation_depth, false);
        track->modulation_phase = 1;
      }
      modulation = advance_pitch_sequence(track);
      changed = true;
    } else {
      const int speed = track->modulation_speed;
      const int period = 4 * speed;
      int phase = track->modulation_phase + 1;
      if (phase >= period) phase = track->modulation_wave == 3 ? period : 0;
      track->modulation_phase = phase;
      int amplitude;
      switch (track->modulation_wave) {
        case 0: case 3: amplitude = phase / 2 - speed; break;
        case 1: amplitude = phase < 2 * speed ? speed : -speed; break;
        default:
          amplitude = phase > 3 * speed ? phase - period :
                      phase > speed ? 2 * speed - phase : phase;
          break;
      }
      modulation = track->modulation_depth * amplitude / speed;
      changed = true;
    }
  }
  if (changed) write_pitch(track, modulation);
}

static int advance_am_sequence(Track* track) {
  if (track->am_wave >= FIRST_USER_WAVE)
    return clamp(-waveform_value(track->am_wave, &track->am_phase, track->am_speed), -128, 127);
  AmplitudeSequence* sequence = &track->am_sequence;
  bool new_interval = false;
  if (sequence->wait && --sequence->wait == 0 && ++sequence->index < 8) {
    sequence->wait = sequence->interval;
    new_interval = true;
  }
  const unsigned index = sequence->index;
  const unsigned period = am_period(track);
  if (sequence->data && (new_interval || sequence->chain) && index < 8 && (sequence->mask & (1u << index))) {
    const unsigned next = sequence->data[index];
    bool ready = sequence->wave_ticks == (track->am_wave == 3 ? 0 : period);
    if (track->am_wave == 1 || track->am_wave == 2)
      ready &= (sequence->level < 0) == (next >= 128);
    sequence->chain = sequence->depth && !ready;
    if (!sequence->chain) set_am_depth(track, next);
  }
  int level = sequence->level;
  if (!sequence->depth || !sequence->wave_ticks) return level;
  if (track->am_wave != 1) {
    level -= sequence->step;
    const unsigned fraction = sequence->remainder + sequence->increment;
    sequence->remainder = fraction;
    if (fraction >= 256) level -= sequence->direction;
    sequence->level = level;
  }
  if (--sequence->wave_ticks == 0 && track->am_wave != 3) {
    sequence->wave_ticks = period;
    sequence->remainder = 0;
    if (track->am_wave == 0) {
      sequence->level = sequence->depth < 0 ? sequence->depth : 0;
    } else if (track->am_wave == 1) {
      sequence->level -= sequence->step;
      sequence->step = -sequence->step;
    } else {
      sequence->step = -sequence->step;
      sequence->direction = -sequence->direction;
    }
  }
  return level;
}

static void update_amplitude_modulation(Track* track) {
  if (!track->am_enabled || (!track->am_depth && !track->am_sequence.data)) return;
  if (track->am_wait) {
    --track->am_wait;
    return;
  }
  const bool midi = is_midi_channel(track->channel);
  if (midi && track->am_sequence.data && !track->am_sequence.pending && track->midi_arcc_mode < 0) {
    AmplitudeSequence* sequence = &track->am_sequence;
    if (sequence->wait && --sequence->wait == 0 && ++sequence->index < 8) {
      sequence->wait = sequence->interval;
      if (sequence->mask & (1u << sequence->index))
        write_midi_arcc(track, sequence->data[sequence->index]);
    }
    return;
  }
  int level;
  if ((!midi && !track->am_sequence.data && track->am_wave < FIRST_USER_WAVE) ||
      (track->am_sequence.data && !track->am_sequence.pending)) {
    level = advance_am_sequence(track);
  } else if (track->am_wave >= FIRST_USER_WAVE) {
    const int sample = waveform_value(track->am_wave, &track->am_phase, track->am_speed);
    level = clamp(track->am_depth < 0 ? -sample : sample, -128, 127);
  } else {
    const int half_period = 2 * track->am_speed;
    const int period = 2 * half_period;
    const int phase = track->am_phase;
    if (phase + 1 < period) ++track->am_phase;
    else track->am_phase = track->am_wave == 3 ? period : 0;

    int fraction, scale = half_period;
    switch (track->am_wave) {
      case 1: fraction = phase < half_period ? 0 : half_period; break;
      case 2: fraction = phase < half_period ? phase : period - phase; break;
      default: fraction = phase; scale = period; break;
    }
    const int start = track->am_depth < 0 ? track->am_depth : 0;
    level = start - track->am_depth * fraction / scale;
  }
  if (!midi || level != track->am_level) {
    track->am_level = level;
    if (midi) write_midi_arcc(track, clamp(track->midi_arcc_base + level, 0, 127));
    else write_volume_mask(track, track->am_mask);
  }
}

static void start_bend(Track* track) {
  if (!track->bend_enabled || !track->bend_delta || track->step <= track->bend_delay) return;
  const int ticks = track->step - track->bend_delay;
  const int delta = track->bend_delta;
  const int remainder = (delta < 0 ? -delta : delta) % ticks;
  track->slide_delay = track->channel < FM_CHANNELS ? fm_effect_wait(track->bend_delay)
                                                    : track->bend_delay;
  track->slide_step = delta / ticks;
  track->slide_fraction = (remainder * 256 + ticks - 1) / ticks;
  track->slide_remainder = 0;
  track->slide_direction = delta < 0 ? -1 : 1;
  track->bend_slide = true;
}

static void set_aftertouch_enabled(Track* track, bool enabled) {
  track->aftertouch_enabled = track->aftertouch_pending = enabled;
  // aftcsw / switch set p_vset_flg for the next FM key-on.
  if (track->channel < FM_CHANNELS) track->reset_levels = !enabled;
  if (!enabled) {
    track->aftertouch_wait = 0;
    track->aftertouch_level = 0xff;
  }
}

static bool branch_forward(Reader* reader, unsigned distance) {
  if (distance >= reader->end - reader->cursor) return false;
  reader->cursor += distance;
  return true;
}

static bool repeat_command(Track* track, Reader* reader, uint8_t command) {
  const uint8_t* args = take(reader, command == 0xc3 ? 3 : 2);
  if (!args) return false;
  if (command == 0xc1) {
    if (args[0] != 0xcf || args[1] == 0 || track->repeat_depth == 8) return false;
    track->repeats[track->repeat_depth++] = (Repeat){reader->cursor - 2, args[1], 1};
    return true;
  }
  if (!track->repeat_depth) {
    // 原版の | はリピート外では通過し、|n の比較には 255 が使われる。
    if (command == 0xc3) return args[0] == 0xff || branch_forward(reader, be16(args + 1));
    return command == 0xc4;
  }
  Repeat* repeat = &track->repeats[track->repeat_depth - 1];
  if (command == 0xc2) {
    if (be16(args) != reader->cursor - repeat->marker) return false;
    if (repeat->iteration == repeat->count) {
      --track->repeat_depth;
    } else {
      ++repeat->iteration;
      reader->cursor = repeat->marker + 2;
    }
  } else if (command == 0xc3 && repeat->iteration != args[0]) {
    return branch_forward(reader, be16(args + 1));
  } else if (command == 0xc4 && repeat->iteration == repeat->count) {
    --track->repeat_depth;
    return branch_forward(reader, be16(args));
  }
  return true;
}

static unsigned work_value(uint8_t command, unsigned old, unsigned value) {
  return (uint8_t)(command == 0xd5 ? value : command == 0xd7 ? old + value : old - value);
}

static unsigned work_word(uint8_t command, unsigned old, unsigned offset, unsigned value) {
  if (offset & 1) return (old & 0xff00) | work_value(command, old & 0xff, value);
  return (work_value(command, old >> 8, value) << 8) | (old & 0xff);
}

static bool write_track_work(Track* track, uint8_t command, unsigned offset, unsigned value) {
  // 原版のオフセットで指定できる、再生ワーク内の対応する値。
  switch (offset) {
    case 0x00: case 0x01: track->step = work_word(command, track->step, offset, value); break;
    case 0x02: case 0x03: track->gate = work_word(command, track->gate, offset, value); break;
    case 0x08: track->fade_speed = work_value(command, track->fade_speed, value); break;
    case 0x1e: track->pan = work_value(command, track->pan, value) & 3; break;
    case 0x1f:
      track->attenuation = clamp(work_value(command, track->attenuation, value), 0, 127);
      break;
    case 0x50: case 0x51:
      track->detune = (int16_t)work_word(command, (uint16_t)track->detune, offset, value);
      break;
    case 0x52: case 0x53:
      if (is_midi_channel(track->channel))
        track->detune = (int16_t)work_word(command, (uint16_t)track->detune, offset, value);
      break;
    case 0x54: case 0x55:
      track->slide_delay = work_word(command, track->slide_delay, offset, value);
      break;
    case 0x56: case 0x57:
      track->bend_delay = work_word(command, track->bend_delay, offset, value);
      break;
    case 0x91: track->am_mask = work_value(command, track->am_mask, value) & 15; break;
    case 0x9a: case 0x9b:
      track->modulation_delay = work_word(command, track->modulation_delay, offset, value);
      break;
    case 0x9c: case 0x9d:
      track->am_delay = work_word(command, track->am_delay, offset, value);
      break;
    case 0xbe: case 0xbf:
      track->modulation_depth =
          (int16_t)work_word(command, (uint16_t)track->modulation_depth, offset, value);
      break;
    case 0xd0: track->pan_position = work_value(command, track->pan_position, value); break;
    case 0xd1: track->suppress_key_off = work_value(command, track->suppress_key_off ? 255 : 0, value) != 0; break;
    case 0xd2: track->pcm_mode = work_value(command, track->pcm_mode, value) & 31; break;
    case 0xd3: track->velocity = clamp(work_value(command, track->velocity, value), 0, 127); break;
    case 0xd7: track->chord_delay = work_value(command, track->chord_delay, value); break;
    case 0xf1: track->am_depth = (int8_t)work_value(command, (uint8_t)track->am_depth, value); break;
    case 0xff: track->user_work = work_value(command, track->user_work, value); break;
    default: return false;
  }
  return true;
}

static bool play_command(Track* track, Reader* reader, uint8_t command) {
  if (track->debug_skip &&
      (command <= 0x80 || command == 0xad || command == 0xcd || command == 0xd0 ||
       command == 0xe0 || command == 0xe2 || command == 0xfe || command == 0x9b))
    return take_track_args(reader, command, NULL) != NULL;
  const uint8_t* args;
  const bool midi = is_midi_channel(track->channel);
  if (command <= 0x80 || command == 0xd0 || command == 0xe0 || command == 0xfe) {
    const bool wide = command == 0xe0 || command == 0xfe;
    args = take(reader, command == 0xe0 ? 11 : wide ? 5 : 2);
    if (!args) return false;
    track->step = wide ? be16(args + 1) : args[0];
    const unsigned gate = wide ? be16(args + 3) : args[1];
    if (track->step == 0 || (command == 0xe0 && args[0] >= 128)) return false;
    const bool tied = track->gate != 0;
    track->gate = gate;
    // A same-note tie skips midi_note_on in the original driver. Keep the
    // portamento endpoint until a real note-on resets the pitch wheel.
    const uint8_t note = wide ? args[0] : command;
    const bool holdSlide = midi && tied && command != 0xe0 && !track->midi_bend_tie &&
                           !track->bend_enabled && midi_note_is_on(track, note);
    if (!holdSlide) track->slide_pitch = 0;
    track->slide_direction = 0;
    track->bend_slide = false;
    if (command == 0xe0) {
      track->slide_delay = be16(args + 5);
      if (track->channel < FM_CHANNELS) track->slide_delay = fm_effect_wait(track->slide_delay);
      track->slide_step = signed_word(args + 7);
      track->slide_fraction = args[9];
      track->slide_remainder = 0;
      track->slide_direction = args[10] == 0xff ? -1 : args[10] == 1;
    }
    // ワード音長のノート番号は上位ビットが立つと休符またはウェイトになる。
    if (note == 0xd0) {
      // 原版の w_com と同様に、ウェイトの開始時にキーオフしない。
      track->gate = 0;
      return true;
    }
    if (midi) {
      if (note < 0x80) {
        if (command != 0xe0) start_bend(track);
        start_midi_note(track, note, tied || track->zero_length_chord, track->zero_length_chord);
        track->zero_length_chord = false;
        track->chord_count = track->chord_next = 0;
      } else if (gate != (wide ? 0xffffu : 0xffu)) {
        track->gate = 0;
        if (!track->suppress_key_off) key_off(track);
      }
      return true;
    }
    if (is_pcm_channel(track->channel)) {
      if (note < 0x80) {
        start_pcm(track, pcm_channel(track), track->pcm_bank * 128u + note,
                  track->pcm_mode, pcm_volume_index(track), track->pan, tied);
      } else if (gate != (wide ? 0xffffu : 0xffu) &&
                 !track->suppress_key_off && !track->damper) {
        key_off(track);
      }
      return true;
    }
    // 原版の do_rest / w_step_key と同様、タイで残った FM 音は
    // 休符のゲート時間が尽きた時点で advance_track がキーオフする。
    if (note >= 0x80) return true;
    if (command != 0xe0) start_bend(track);
    start_note(track, note, track->key_on && tied);
    return true;
  }

  switch (command) {
    case 0x82:
      if (track->channel < FM_CHANNELS) output.write_opm(0x0f, 0);
      return true;
    case 0x83:
      track->sync_state = track->sync_state == SYNC_RECEIVED ? SYNC_IDLE : SYNC_WAITING;
      return true;
    case 0x84:
      if (track->saved_velocity != 0xff) {
        track->velocity = track->saved_velocity;
        track->saved_velocity = 0xff;
        const uint8_t next = reader->cursor < reader->end ? song[reader->cursor] : 0xff;
        if (next != 0xaa && next != 0xab && next != 0xb6 && next != 0xb9 &&
            next != 0xca && next != 0xcb) apply_velocity(track);
      }
      return true;
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: {
      args = take(reader, 2);
      if (!args) return false;
      const unsigned value = be16(args);
      if (command == 0x90) {
        set_timer(value);
      } else if (command == 0x91) {
        set_tempo(value);
      } else if (command == 0x92) {
        const uint16_t next = (uint16_t)(timer_value + value);
        set_timer(next < 255 ? next : 255);
      } else if (command == 0x93) {
        set_timer(timer_value >= value ? timer_value - value : 0);
      } else if (command == 0x94) {
        const uint16_t next = (uint16_t)(tempo + value);
        set_tempo(next < ZMUSIC_MAX_TEMPO ? next : ZMUSIC_MAX_TEMPO);
      } else {
        const uint16_t next = (uint16_t)(tempo - value);
        set_tempo(next > ZMUSIC_MIN_TEMPO ? next : ZMUSIC_MIN_TEMPO);
      }
      explicit_tempo = true;
      return true;
    }
    case 0x98:
      args = take(reader, 2);
      if (!args) return false;
      if (args[0] <= 3 || (args[0] >= FIRST_USER_WAVE && args[0] < FIRST_USER_WAVE + USER_WAVES)) {
        track->modulation_wave = args[0];
        track->modulation_phase = 0;
      }
      if (args[1] <= 3 || (args[1] >= FIRST_USER_WAVE && args[1] < FIRST_USER_WAVE + USER_WAVES)) {
        track->am_wave = args[1];
        track->am_phase = 0;
      }
      return true;
    case 0x99:
      args = take(reader, 2);
      if (!args) return false;
      if (args[0] <= 2) track->midi_mod_mode = (int)args[0] - 1;
      if (args[1] <= 1) track->midi_arcc_mode = (int)args[1] - 1;
      return true;
    case 0x9a:
      args = take(reader, 3);
      if (!args) return false;
      if (midi) {
        if (args[0] < 128) track->midi_arcc = args[0];
        if (args[1] != 0xff) track->midi_arcc_reset = args[1];
        if (args[2] < 128) track->midi_arcc_base = args[2];
      } else if (args[0] != 0xff) {
        track->am_mask = args[0] & 0x0f;
      }
      return true;
    case 0x9c:
      args = take(reader, 2);
      if (!args) return false;
      if (args[0] != 0xff) track->modulation_hold = args[0] != 0;
      if (args[1] != 0xff) track->am_hold = args[1] != 0;
      return true;
    case 0xa0:
    case 0xa1:
      args = take(reader, 1);
      if (!args || args[0] == 0 || args[0] > MAX_VOICES) return false;
      if (midi) {
        if (args[0] > 128) return false;
        send_midi(track, 0xc0, args[0] - 1, 0);
        return true;
      }
      if (is_pcm_channel(track->channel)) {
        if (args[0] > 4) return false;
        track->pcm_bank = args[0] - 1;
        return true;
      }
      track->am_mask = carriers[voices[args[0] - 1][0] & 7];
      load_voice(track, voices[args[0] - 1], command == 0xa0);
      return true;
    case 0xa3: {
      args = take(reader, 1);
      if (!args || args[0] > 31) return false;
      const uint8_t channel = args[0];
      if (channel != track->channel) {
        key_off(track);
        if (track->channel < FM_CHANNELS && voice_owner[track->channel] == track)
          voice_owner[track->channel] = NULL;
        if (channel < FM_CHANNELS && voice_owner[channel] == track) voice_owner[channel] = NULL;
        track->damper_next = 0;
        track->gate = 0;
        track->midi_pitch = 0;
        track->midi_tie_pitch = 0;
        track->midi_modulation = 0;
        track->channel = channel;
        track->fm_pitch_active = false;
        track->fm_pmod_active = false;
        for (unsigned i = 0; i < track_count; ++i) {
          if (tracks[i].channel != channel) continue;
          track->attenuation = tracks[i].attenuation;
          break;
        }
      }
      return true;
    }
    // Legacy MIDI data uses A4 cc / E5 v0..v7 instead of 9A / EF.
    case 0xa4:
      args = take(reader, 1);
      if (!midi || !args || args[0] >= 128) return false;
      track->midi_arcc = args[0];
      return true;
    case 0xa5:
      args = take(reader, 1);
      if (!args) return false;
      if (track->channel < FM_CHANNELS) output.write_opm(0x0f, 0x80 | (args[0] & 31));
      return true;
    case 0xa6: {
      args = take(reader, 1);
      if (!args) return false;
      const int speed = args[0] < 128 ? args[0] : (int)args[0] - 256;
      start_fade(track, speed, 62);
      return true;
    }
    case 0xa2:
    case 0xa9:
      args = take(reader, 1);
      if (!args) return false;
      if (command == 0xa2) pcm_effect_mode = args[0];
      if (is_pcm_channel(track->channel)) track->pcm_mode = args[0];
      return true;
    case 0xa7:
      args = take(reader, 1);
      if (!args) return false;
      if (midi) {
        midi_control(track, 64, args[0]);
        return true;
      }
      track->damper = args[0] != 0;
      if (!track->damper) {
        track->damper_next = 0;
        key_off(track);
      }
      return true;
    case 0xa8:
      args = take(reader, 1);
      if (!args) return false;
      if (midi) midi_bend_range(track, args[0]);
      return true;
    case 0xb7:
      args = take(reader, 1);
      if (!args) return false;
      pcm_effect_pan = args[0] & 3;
      if (is_pcm_channel(track->channel)) track->pan = pcm_effect_pan;
      return true;
    case 0xb8:
      args = take(reader, 1);
      if (!args) return false;
      pcm_effect_protected = args[0] != 0;
      return true;
    case 0x9b: {
      args = take(reader, 2);
      if (!args) return false;
      const unsigned channel = is_pcm_channel(track->channel) ? pcm_channel(track) : 0;
      if (pcm_effect_protected) {
        if (pcm_playing ? pcm_playing(channel) : pcm_owner[channel] != NULL) return true;
        pcm_effect_protected = false;
      }
      start_pcm(track, channel, be16(args), pcm_effect_mode, 8, pcm_effect_pan, false);
      return true;
    }
    case 0xac:
      args = take(reader, 1);
      if (!args) return false;
      track->suppress_key_off = args[0] != 0;
      return true;
    case 0xad:
    case 0xcd:
      args = take(reader, 1);
      if (!args) return false;
      // 原版のコンパイラは r*0 を $AD/$CD, $80 に変換する。
      if (args[0] == 0x80 || args[0] == 0xd0) return true;
      if (args[0] > 0x80) return false;
      if (midi) {
        start_midi_note(track, args[0], track->gate != 0 || track->zero_length_chord, command == 0xcd);
        track->zero_length_chord = command == 0xcd;
        return true;
      }
      if (is_pcm_channel(track->channel)) {
        start_pcm(track, pcm_channel(track), track->pcm_bank * 128u + args[0],
                  track->pcm_mode, pcm_volume_index(track), track->pan, command == 0xcd);
        return true;
      }
      if (command == 0xcd) {
        track->gate = 0;
        start_held_note(track, args[0], true, false);
        track->zero_length_chord = true;
      } else {
        start_note(track, args[0], track->gate != 0);
      }
      return true;
    case 0xae:
      args = take(reader, 1);
      if (!args) return false;
      track->am_depth = args[0] < 128 ? args[0] : (int)args[0] - 256;
      track->am_enabled = track->am_depth != 0;
      track->am_sequence = (AmplitudeSequence){0};
      track->am_phase = 0;
      track->am_wait = track->am_delay;
      return true;
    case 0xaf: case 0xce:
      args = take(reader, 1);
      if (!args || args[0] >= MAX_TRACKS) return false;
      for (unsigned i = 0; i < track_count; ++i) {
        Track* target = &tracks[i];
        if (target->number != args[0]) continue;
        if (command == 0xaf) {
          if (target->active)
            target->sync_state = target->sync_state == SYNC_WAITING ? SYNC_IDLE : SYNC_RECEIVED;
        } else if (target != track) {
          target->pc = target->start;
          target->step = 1;
          target->repeat_depth = 0;
          target->active = true;
          if (target->sync_state == SYNC_WAITING) target->sync_state = SYNC_IDLE;
        }
        break;
      }
      return true;
    case 0xb0: case 0xb1: case 0xb2: case 0xb3: {
      static const uint8_t pan_positions[] = {64, 0, 127, 64};
      track->pan = command & 3;
      track->pan_position = pan_positions[track->pan];
      if (midi && track->pan == 0) track->velocity = 0;
      write_pan(track);
      return true;
    }
    case 0xb4: case 0xc8: case 0xc9:
      args = take(reader, 1);
      if (!args || args[0] > 127) return false;
      set_pan_position(track, command, args[0]);
      return true;
    case 0xb5:
      args = take(reader, 2);
      if (!args) return false;
      if (midi) {
        midi_control(track, args[0], args[1]);
        return true;
      }
      if (args[0] == 0x12) set_timer(args[1]);
      if (args[0] < 0x10 || args[0] > 0x14) output.write_opm(args[0], args[1]);
      return true;
    case 0xaa: case 0xab: case 0xb6:
      args = take(reader, 1);
      if (!args) return false;
      if (command == 0xb6) {
        set_attenuation(track, clamp(args[0], 0, 127));
      } else {
        const int change = command == 0xaa ? -(int)args[0] : args[0];
        set_attenuation(track, clamp(track->attenuation + change, 0, 127));
      }
      return true;
    case 0xb9: case 0xca: case 0xcb:
      args = take(reader, 1);
      if (!args) return false;
      if (command == 0xb9) {
        track->velocity = clamp(args[0], 0, 127);
      } else {
        const int change = command == 0xca ? args[0] : -(int)args[0];
        track->velocity = clamp(track->velocity + change, 0, 127);
      }
      apply_velocity(track);
      return true;
    case 0xd9: case 0xda: case 0xdb:
      args = take(reader, 1);
      if (!args) return false;
      if (track->saved_velocity == 0xff) track->saved_velocity = track->velocity;
      if (command == 0xd9) {
        track->velocity = clamp(args[0], 0, 127);
      } else {
        const int change = command == 0xda ? args[0] : -(int)args[0];
        track->velocity = clamp(track->saved_velocity + change, 0, 127);
      }
      apply_velocity(track);
      return true;
    case 0xbb:
      args = take(reader, 1);
      if (!args) return false;
      track->modulation_enabled = args[0] != 0;
      track->fm_pmod_active = false;
      track->modulation_phase = 0;
      track->modulation_wait = midi ? track->modulation_delay : fm_effect_wait(track->modulation_delay);
      if (midi && !track->modulation_enabled) write_midi_modulation(track, 0);
      if (!track->modulation_enabled && (midi ||
          (track->channel < FM_CHANNELS && track->key_on && key_owner[track->channel] == track)))
        write_pitch(track, 0);
      return true;
    case 0xbc:
      args = take(reader, 1);
      if (!args) return false;
      track->am_enabled = args[0] != 0;
      if (!track->am_enabled) {
        track->am_level = 0;
        if (midi && track->midi_arcc_reset < 128)
          write_midi_arcc(track, track->midi_arcc_reset);
        if (track->channel < FM_CHANNELS) track->reset_levels = true;
      }
      return true;
    case 0xbd:
      args = take(reader, 1);
      if (!args) return false;
      track->bend_enabled = args[0] != 0;
      return true;
    case 0xbe:
      args = take(reader, 1);
      if (!args) return false;
      set_aftertouch_enabled(track, args[0] != 0);
      return true;
    case 0xbf:
      key_off(track);
      return true;
    case 0xc0:
      args = take(reader, 1);
      if (!args) return false;
      if (*args <= 2) return true;
      if (*args == 11 || *args == 12) {
        if (!track->debug_skip) track->debug_skip = *args;
        else if (track->debug_skip == *args) track->debug_skip = 0;
        return true;
      }
      if (*args == 3) {
        if (!track->dc_taken) {
          track->dc_taken = true;
          if (!track->coda) track->coda = reader->cursor;
          track->repeat_depth = 0;
          reader->cursor = track->start;
        }
        return true;
      }
      if (*args == 4) {
        track->segno = reader->cursor;
        return true;
      }
      if (*args == 5) {
        if (track->segno && !track->ds_taken) {
          track->ds_taken = true;
          if (!track->coda) track->coda = reader->cursor;
          reader->cursor = track->segno;
        }
        return true;
      }
      if (*args == 6) {
        track->coda = reader->cursor;
        return true;
      }
      if (*args == 7) {
        if (track->coda) reader->cursor = track->coda;
        return true;
      }
      if (args[0] == 9) {
        track->loop = reader->cursor;
        return true;
      }
      if (args[0] == 10 && track->loop && track->loop < reader->cursor - 2) {
        ++track->loops;
        track->repeat_depth = 0;
        track->segno = track->coda = 0;
        track->dc_taken = track->ds_taken = false;
        reader->cursor = track->loop;
        return true;
      }
      if (args[0] == 8 && !track->dc_taken && !track->ds_taken) return true;
      if (args[0] != 8 && args[0] != 10) return false;
      // [FINE] または [DO] が存在しない [LOOP] はトラックを終了する。
      track->active = false;
      key_off(track);
      return true;
    case 0xc1: case 0xc2: case 0xc3: case 0xc4:
      return repeat_command(track, reader, command);
    case 0xc5:
      args = take(reader, 1);
      if (!args) return false;
      track->midi_bend_tie = args[0] != 0;
      return true;
    case 0xba: case 0xc7: {
      // mml_switch / switch: SION2's older $BA stores one byte per flag
      // (rsk_plus9), while $C7 packs the same switches into a bit mask.
      args = take(reader, command == 0xba ? 8 : 1);
      if (!args) return false;
      unsigned switches = args[0];
      if (command == 0xba) {
        switches = 0;
        for (unsigned bit = 0; bit < 4; ++bit)
          if (args[bit]) switches |= 1u << bit;
      }
      track->modulation_enabled = (switches & 1) != 0;
      if (track->channel < FM_CHANNELS && !track->modulation_enabled) {
        track->fm_pmod_active = false;
        track->modulation_wait = fm_effect_wait(track->modulation_delay);
      }
      track->am_enabled = (switches & 2) != 0;
      track->bend_enabled = (switches & 4) != 0;
      if (!track->am_enabled) {
        track->am_level = 0;
        track->am_wait = track->am_delay;
      }
      if (midi && !track->modulation_enabled) {
        write_midi_modulation(track, 0);
        write_pitch(track, 0);
      }
      set_aftertouch_enabled(track, (switches & 8) != 0);
      return true;
    }
    case 0xcc: {
      args = take(reader, 1);
      if (!args) return false;
      int speed = args[0] < 128 ? args[0] : (int)args[0] - 256;
      if (speed) {
        for (unsigned i = 0; i < track_count; ++i) {
          if (tracks[i].active && tracks[i].fade_direction) return true;
        }
        if (speed > 85) speed = 16;
        else if (speed < -85) speed = -16;
      }
      for (unsigned i = 0; i < track_count; ++i) {
        if (tracks[i].active) start_fade(&tracks[i], speed, 64);
      }
      return true;
    }
    case 0x96: case 0x97: case 0xd1:
      args = take(reader, command == 0xd1 ? 4 : 2);
      if (!args) return false;
      if (command == 0xd1) track->detune = signed_word(args + (midi ? 2 : 0));
      else track->detune = clamp(track->detune + (command == 0x96 ? 1 : -1) * (int)be16(args),
                                midi ? -8192 : -7680, midi ? 8191 : 7680);
      track->bend_enabled = false;
      if (track->bend_slide) {
        track->slide_pitch = 0;
        track->slide_direction = 0;
        track->bend_slide = false;
      }
      if (midi || (track->channel < FM_CHANNELS && track->key_on && key_owner[track->channel] == track))
        write_pitch(track, 0);
      return true;
    case 0xd2: case 0xd3:
      args = take(reader, command == 0xd2 ? 4 : 2);
      if (!args) return false;
      if (!midi) return true;
      if (command == 0xd3) {
        midi_control(track, 0, args[0]);
        midi_control(track, 32, args[1]);
      } else {
        midi_control(track, 99, args[0]);
        midi_control(track, 98, args[1]);
        midi_control(track, 6, args[2]);
        if (args[3] < 128) midi_control(track, 38, args[3]);
      }
      return true;
    case 0xd5: case 0xd7: case 0xd8:
      args = take(reader, 2);
      return args && write_track_work(track, command, args[0], args[1]);
    case 0xd6: {
      args = take(reader, 4);
      if (!args) return false;
      const unsigned speed = be16(args);
      if (speed > 32767) return false;
      if (speed) {
        track->modulation_speed = speed;
        track->modulation_phase = 0;
      }
      const unsigned am_speed = be16(args + 2);
      if (am_speed > 32767) return false;
      if (am_speed) {
        track->am_speed = am_speed;
        track->am_phase = 0;
      }
      return true;
    }
    case 0xe1:
      args = take(reader, 11);
      if (!args) return false;
      track->detune = signed_word(args + (midi ? 4 : 0));
      track->bend_delta = signed_word(args + (midi ? 6 : 2));
      track->bend_delay = be16(args + 8);
      track->bend_enabled = args[10] != 0;
      return true;
    case 0xe2:
      return start_chord(track, reader);
    case 0xe3:
      args = take(reader, sizeof(track->aftertouch));
      if (!args) return false;
      memcpy(track->aftertouch, args, sizeof(track->aftertouch));
      track->aftertouch_enabled = track->aftertouch_pending = true;
      return true;
    case 0xe6:
      args = take(reader, 2);
      if (!args) return false;
      track->modulation_depth = signed_word(args);
      track->modulation_enabled = track->modulation_depth != 0;
      // soft_pmd prepares the new depth. Keep the current FM triangle
      // running through a rest until calc_param starts the next note.
      if (midi || !track->fm_pmod_active || track->gate || track->pitch_sequence.data ||
          track->modulation_wave != 2) {
        track->pitch_sequence = (PitchSequence){0};
        track->modulation_phase = 0;
      } else {
        // calc_pmd replaces p_pmod_rvs immediately, but not p_pmod_step2.
        track->pitch_sequence.fraction = pitch_fraction(track->modulation_depth,
                                                       track->modulation_speed);
      }
      return true;
    case 0xe8: {
      args = take(reader, 4);
      if (!args) return false;
      const unsigned delay = be16(args);
      if (delay != 0xffff) track->modulation_delay = delay;
      const unsigned am_delay = be16(args + 2);
      if (am_delay != 0xffff) track->am_delay = am_delay;
      return true;
    }
    case 0xea: case 0xec: {
      size_t length;
      args = take_track_args(reader, command, &length);
      if (!args) return false;
      if (midi_output && command == 0xea) {
        const uint8_t header[] = {0xf0, track->midi_maker, track->midi_device, track->midi_model, 0x12};
        const uint8_t end = 0xf7;
        midi_output(header, sizeof(header));
        midi_output(args, length - 1);  // $FF は ZMD 上の終端。
        midi_output(&end, 1);
      } else if (midi_output) {
        midi_output(args, length);
      }
      return true;
    }
    case 0xeb:
      args = take(reader, 3);
      if (!args) return false;
      track->midi_maker = args[0] & 127;
      track->midi_device = args[1] & 127;
      track->midi_model = args[2] & 127;
      return true;
    case 0xed:
      args = take(reader, 3);
      if (!args) return false;
      if (midi && track->midi_maker == 0x41 && track->midi_model == 0x16) {
        if (midi_output && args[0] > 0 && args[0] < 128) {
          const uint8_t address = args[0] <= 8 ? (args[0] - 1) * 16 + 6 : 6;
          const uint8_t page = args[0] <= 8 ? 0 : 1;
          const uint8_t value = args[1] & 1;
          const uint8_t checksum = (128 - (3 + page + address + value)) & 127;
          const uint8_t message[] = {0xf0, 0x41, track->midi_device, 0x16, 0x12,
                                     3, page, address, value, checksum, 0xf7};
          midi_output(message, sizeof(message));
        }
      } else if (midi) {
        if (args[0] < 128) midi_control(track, 91, args[0]);
        if (args[1] < 128) midi_control(track, 93, args[1]);
      }
      return true;
    case 0xee:
      args = take(reader, 17);
      if (!args) return false;
      if (!track->pitch_sequence.data || !track->modulation_enabled)
        track->pitch_sequence.chain = 1;
      track->pitch_sequence.data = args;
      track->pitch_sequence.pending = true;
      track->modulation_enabled = true;
      return true;
    case 0xe5:
    case 0xef:
      if (command == 0xe5 && !midi) return false;
      args = take(reader, command == 0xe5 ? 8 : 9);
      if (!args) return false;
      track->am_sequence.mask = command == 0xe5 ? 0xff : *args++;
      track->am_sequence.data = args;
      track->am_sequence.pending = true;
      track->am_enabled = true;
      return true;
    case 0xf0:
      return true;
    case 0xf1:
      args = take(reader, 2);
      return args && branch_forward(reader, be16(args));
    case 0xf2:
      args = take(reader, 2);
      if (!args || be16(args) > reader->cursor - track->start) return false;
      reader->cursor -= be16(args);
      return true;
    case 0xfc: case 0xfd:
      args = take(reader, 2);
      if (!args || args[0] >= 128 || args[1] >= 128) return false;
      if (midi && command == 0xfc) midi_note_off(track, args[0], args[1]);
      if (midi && command == 0xfd) {
        track->velocity = args[1];
        midi_note_on(track, args[0], args[1]);
      }
      return true;
    case 0xff:
      track->active = false;
      key_off(track);
      return true;
    default:
      return false;
  }
}

static bool advance_fade(Track* track, uint16_t* midi_fade_channels) {
  if (!track->fade_direction) return true;
  // 原版と同様に毎tickで速度値を加え、繰り上がるたびにゲインを1段動かす。
  const bool midi = is_midi_channel(track->channel);
  const bool pcm = is_pcm_channel(track->channel);
  uint8_t speed = track->fade_speed;
  if (pcm) speed *= track->fade_direction > 0 ? 2 : 3;
  if (midi) speed *= 2;
  const unsigned fraction = track->fade_fraction + speed;
  track->fade_fraction = fraction;
  if (fraction < 256) return true;

  if (midi) {
    // 原版の fo_flg と同様に、同じ MIDI CH へのフェード出力は毎 tick 1 回まで。
    const uint16_t channel_bit = 1u << (track->channel - MIDI_FIRST);
    if (!(*midi_fade_channels & channel_bit)) {
      *midi_fade_channels |= channel_bit;
      write_midi_volume(track);
    }
    track->fade_gain += track->fade_direction;
    if (track->fade_gain && track->fade_gain <= 128) return true;

    const bool fading_in = track->fade_direction > 0;
    for (unsigned i = 0; i < track_count; ++i) {
      Track* other = &tracks[i];
      if (!other->active || other->channel != track->channel) continue;
      other->fade_direction = 0;
      if (!fading_in) {
        key_off(other);
        other->active = false;
      }
    }
    return fading_in;
  }

  if (pcm) {
    const uint8_t previous_volume = pcm_volume_index(track);
    track->fade_gain += track->fade_direction;
    if (track->fade_gain == 128) track->fade_direction = 0;
    if (previous_volume != pcm_volume_index(track)) update_pcm_volume(track);
    if (track->fade_gain) return true;
  } else {
    // interrupt.s fo_0 / fmfo0: output the current level before stepping it.
    const unsigned attenuation = 127 - (((127 - track->attenuation) * track->fade_gain) >> 7);
    if (track->has_voice) write_volume(track);
    if (track->fade_direction > 0) {
      if (track->fade_gain == 128) track->fade_direction = 0;
      else ++track->fade_gain;
      return true;
    }
    --track->fade_gain;
    if (attenuation <= 80) return true;
  }
  track->fade_direction = 0;
  key_off(track);
  track->active = false;
  return false;
}

static void advance_track(Track* track, uint16_t* midi_fade_channels) {
  if (!advance_fade(track, midi_fade_channels)) return;
  if (track->sync_state == SYNC_WAITING) return;
  const bool midi = is_midi_channel(track->channel);
  if (track->gate && --track->gate == 0 && !track->suppress_key_off && (!track->damper || midi))
    key_off(track);
  // int_play_ope はキーオフ後もリリース音を変調し、次の音符の直前まで進める。
  const bool fm = track->channel < FM_CHANNELS && track->fm_pitch_active &&
                  voice_owner[track->channel] == track && !track->damper;
  // port_ope も次の音符を読む前に最終ステップまで進める。
  const bool fmPitch = fm && (track->slide_direction ||
      (track->fm_pmod_active && track->modulation_enabled && !track->pitch_sequence.data &&
       (track->modulation_wave == 1 || track->modulation_wave == 2)));
  const bool fmAm = fm && track->am_enabled && !track->am_sequence.data &&
                    track->am_wave < FIRST_USER_WAVE;
  if (fmAm) update_amplitude_modulation(track);
  // int_ope_midi runs port_ope before dec_step, including the final tick.
  const bool midiPort = midi && track->step && track->slide_direction && !track->bend_slide;
  if (fmPitch || midiPort) update_pitch_effects(track);
  if (track->step && --track->step) {
    if (track->chord_next < track->chord_count && --track->chord_wait == 0) {
      start_chord_voice(track);
      track->chord_wait = track->chord_delay;
    }
    if (track->key_on && (midi ||
        (track->channel < FM_CHANNELS && key_owner[track->channel] == track))) {
      if (!fmPitch && !midiPort) update_pitch_effects(track);
      if (!fmAm) update_amplitude_modulation(track);
    }
    if (track->key_on && track->aftertouch_enabled && track->aftertouch_index < 8 &&
        track->aftertouch_wait && --track->aftertouch_wait == 0) {
      apply_aftertouch(track);
      track->aftertouch_wait = track->aftertouch_step;
    }
    return;
  }

  Reader reader = {song, track->pc, track->end};
  // 壊れたループを含むファイルでもメインループを占有しない。
  for (unsigned i = 0; i < 1024; ++i) {
    const size_t offset = reader.cursor;
    const uint8_t* command = take(&reader, 1);
    if (!command || !play_command(track, &reader, *command)) {
      command_failed = true;
      failed_offset = offset;
      failed_command = command ? *command : 0;
      return;
    }
    if (track->step || !track->active || track->sync_state == SYNC_WAITING) {
      track->pc = reader.cursor;
      return;
    }
  }
  command_failed = true;
  failed_offset = reader.cursor;
  failed_command = reader.cursor < reader.end ? song[reader.cursor] : 0;
}

static bool track_has_output(const Track* track) {
  if (track->channel < FM_CHANNELS) return true;
  if (track->midi_events && midi_output) return true;
  return is_pcm_channel(track->channel) && pcm_output != NULL;
}

bool zmusic_tick(void) {
  uint16_t midi_fade_channels = 0;
  for (unsigned i = 0; i < track_count; ++i) {
    Track* track = &tracks[i];
    if (!track->active) continue;
    advance_track(track, &midi_fade_channels);
    if (command_failed) {
      if (track->channel >= FM_CHANNELS && !(track->midi_events && midi_output)) {
        key_off(track);
        track->active = false;
        command_failed = false;
        continue;
      }
      zmusic_stop();
      return false;
    }
  }
  for (unsigned i = 0; i < track_count; ++i) {
    if (tracks[i].active && track_has_output(&tracks[i])) return true;
  }
  return false;
}

void zmusic_stop(void) {
  for (unsigned i = 0; i < track_count; ++i) {
    key_off(&tracks[i]);
    tracks[i].active = false;
  }
  for (unsigned i = 0; i < 8; ++i) release_pcm(i);
}

uint32_t zmusic_interval_us(void) {
  return (256u - (uint8_t)timer_value) * 256u;
}

uint16_t zmusic_whole_note_ticks(void) {
  return whole_note_ticks;
}

uint16_t zmusic_tempo_bpm(void) {
  return explicit_tempo ? tempo : 0;
}

bool zmusic_reached_loop_count(unsigned count) {
  if (count == 0) return false;
  bool playing = false;
  for (unsigned i = 0; i < track_count; ++i) {
    if (!tracks[i].active || !track_has_output(&tracks[i])) continue;
    if (tracks[i].loops < count) return false;
    playing = true;
  }
  return playing;
}

bool zmusic_command_error(size_t* offset, uint8_t* command) {
  if (!command_failed) return false;
  *offset = failed_offset;
  *command = failed_command;
  return true;
}
