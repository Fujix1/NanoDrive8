#ifndef OTG_H
#define OTG_H

#include <esp_err.h>
#include <stdbool.h>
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
  bool quickTime;
  char title[OTG_TITLE_CAPACITY];
} otg_status_t;

void otg_start(void);
// Open an SMF from a mounted VFS path after otg_start().
esp_err_t otg_open_file(const char* path);
esp_err_t otg_open_sd_track(const char* path, uint32_t number, uint32_t count);
esp_err_t otg_play_sd_file(const char* path);
esp_err_t otg_play_sd_track(const char* path, uint32_t number, uint32_t count);
void otg_play(void);
void otg_pause(void);
void otg_reset(void);
void otg_request_playback(void);  // Toggle play/pause.
otg_status_t otg_get_status(void);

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
  otg_status_t status() const { return otg_get_status(); }
};

extern const MidiPlayer MIDI;
#endif

#endif
