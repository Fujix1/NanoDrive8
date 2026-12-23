#ifndef SMF_H
#define SMF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMF_MAX_TRACKS 64

typedef struct {
  const uint8_t* cursor;
  const uint8_t* end;
  uint32_t tick;
  uint8_t runningStatus;
  uint8_t port;  // FF 21, defaults to A (0) per track.
} smf_track_t;

typedef struct {
  smf_track_t tracks[SMF_MAX_TRACKS];
  uint16_t trackCount;
  uint16_t division;
  uint32_t tick;
  uint32_t tempo;
  uint32_t remainder;
  uint64_t timeUs;
  const uint8_t* systemCursor;
  const uint8_t* systemEnd;
  bool systemExclusive;
  bool systemStart;
  uint8_t systemPort;
  uint32_t* scanDevices;  // Non-null only on the private pre-playback scanner.
} smf_player_t;

typedef struct {
  smf_player_t start;
  bool valid;
} smf_loop_t;

typedef struct {
  uint64_t timeUs;
  uint8_t bytes[3];
  uint8_t cin;
  uint8_t port;
} smf_event_t;

typedef enum { SMF_EVENT, SMF_END, SMF_INVALID } smf_result_t;

bool smf_start(smf_player_t* player, const uint8_t* data, size_t size);
smf_result_t smf_next(smf_player_t* player, smf_event_t* event);
smf_result_t smf_next_loop(smf_player_t* player, smf_event_t* event, smf_loop_t* loop);
// Inspect all tracks without advancing playback or sending MIDI.
void smf_scan(const smf_player_t* initial, uint32_t* devices, bool* usesBothPorts);
// Read the sequence name from the first track without moving the playback cursor.
size_t smf_read_title(const smf_player_t* initial, const uint8_t** text);

#endif
