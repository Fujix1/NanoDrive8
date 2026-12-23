#ifndef OTG_H
#define OTG_H

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  OTG_STATE_STARTING,
  OTG_STATE_WAITING,
  OTG_STATE_DETACHED,
  OTG_STATE_CONNECTED,
  OTG_STATE_ERROR,
} otg_state_t;

typedef enum {
  OTG_DEVICE_UNKNOWN,
  OTG_DEVICE_OTHER,
  OTG_DEVICE_MIDI_NO_OUT,
  OTG_DEVICE_MIDI_OUT,
  OTG_DEVICE_MIDI_IN_OUT,
  OTG_DEVICE_MIDI_IN,
} otg_device_t;

typedef enum {
  OTG_PLAYBACK_UNAVAILABLE,
  OTG_PLAYBACK_READY,
  OTG_PLAYBACK_PLAYING,
  OTG_PLAYBACK_PAUSED,
  OTG_PLAYBACK_DONE,
  OTG_PLAYBACK_ERROR,
} otg_playback_t;

typedef enum { SMF_PORT_AUTO, SMF_PORT_A, SMF_PORT_B } smf_port_mode_t;

enum { OTG_TITLE_CAPACITY = 256 };

typedef struct {
  otg_state_t state;
  esp_err_t error;
  esp_err_t fileError;
  uint16_t vendorId;
  uint16_t productId;
  otg_device_t device;
  otg_playback_t playback;
  uint64_t positionUs;
  uint32_t trackNumber;
  uint32_t trackCount;
  bool outputReady;
  smf_port_mode_t smfPort;  // Effective route. AUTO means separate USB cables A and B.
  bool quickTime;
  bool usesBothPorts;
  char title[OTG_TITLE_CAPACITY];
  uint32_t midiDevices;
} otg_status_t;

typedef struct {
  uint32_t keys[4];  // MIDI note 0..127, merged across channels
  uint8_t level[16];
  uint8_t pan[16];
  uint8_t note[16];  // Last note-on, 0xff before the first note
} otg_smf_visual_t;

// Nonblocking. Consumes only the latched meter peaks.
bool otg_take_smf_visual(otg_smf_visual_t* out);

// Call otg_close_file() before the player reuses the supplied file buffer.
void otg_start(uint8_t* cache, size_t capacity);
// Open an SMF from a mounted VFS path after otg_start().
esp_err_t otg_open_file(const char* path);
esp_err_t otg_open_sd_track(const char* path, uint32_t number, uint32_t count);
esp_err_t otg_play_sd_file(const char* path);
esp_err_t otg_play_sd_track(const char* path, uint32_t number, uint32_t count);
void otg_set_smf_port(smf_port_mode_t mode);
void otg_set_smf_loops(uint16_t count, uint16_t fadeMs);
void otg_play(void);
void otg_pause(void);
void otg_reset(void);
void otg_close_file(void);
void otg_request_playback(void);  // Toggle play/pause.
otg_status_t otg_get_status(void);

// A new value is published on every change of MIDI output availability. Bit 0 is readiness.
uint32_t otg_midi_connection(void);
bool otg_begin_midi_stream(uint32_t connection, bool laOnly);
void otg_fade_midi_stream(uint16_t durationMs);
// Prioritize Note On over selected controls on other channels within this song tick.
void otg_set_midi_tick(bool active);
bool otg_send_midi_bytes(const uint8_t* data, size_t size);
bool otg_midi_stream_pending(void);

#ifdef __cplusplus
}

// Paths begin at the SD card root, for example "/midi/song.mid".
class MidiPlayer {
 public:
  esp_err_t open(const char* path, uint32_t number, uint32_t count) const {
    return otg_open_sd_track(path, number, count);
  }
  esp_err_t play(const char* path) const { return otg_play_sd_file(path); }
  esp_err_t play(const char* path, uint32_t number, uint32_t count) const {
    return otg_play_sd_track(path, number, count);
  }
  void pause() const { otg_pause(); }
  void reset() const { otg_reset(); }
  void close() const { otg_close_file(); }
  otg_status_t status() const { return otg_get_status(); }
};

extern const MidiPlayer MIDI;
#endif

#endif
