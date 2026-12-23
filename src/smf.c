#include "smf.h"
#include "midi_devices.h"

#include <string.h>

static uint16_t readBe16(const uint8_t* data) {
  return ((uint16_t)data[0] << 8) | data[1];
}

static uint32_t readBe32(const uint8_t* data) {
  return ((uint32_t)readBe16(data) << 16) | readBe16(data + 2);
}

static bool readVariableLength(smf_track_t* track, uint32_t* value) {
  *value = 0;
  for (int i = 0; i < 4 && track->cursor < track->end; ++i) {
    const uint8_t byte = *track->cursor++;
    *value = (*value << 7) | (byte & 0x7F);
    if (!(byte & 0x80)) return true;
  }
  return false;
}

static bool readNextTick(smf_track_t* track) {
  uint32_t delta;
  if (!readVariableLength(track, &delta) || delta > UINT32_MAX - track->tick) return false;
  track->tick += delta;
  return true;
}

bool smf_start(smf_player_t* player, const uint8_t* data, size_t size) {
  if (size < 14 || memcmp(data, "MThd", 4) != 0) return false;
  const uint32_t headerSize = readBe32(data + 4);
  if (headerSize < 6 || headerSize > size - 8) return false;

  memset(player, 0, sizeof(*player));
  const uint16_t format = readBe16(data + 8);
  player->trackCount = readBe16(data + 10);
  player->division = readBe16(data + 12);
  if (format > 1 || player->trackCount == 0 || player->trackCount > SMF_MAX_TRACKS ||
      (format == 0 && player->trackCount != 1) ||
      player->division == 0 || (player->division & 0x8000)) {
    return false;
  }

  player->tempo = 500000;
  const uint8_t* cursor = data + 8 + headerSize;
  const uint8_t* end = data + size;
  for (uint16_t i = 0; i < player->trackCount; ++i) {
    if (end - cursor < 8 || memcmp(cursor, "MTrk", 4) != 0) return false;
    const uint32_t trackSize = readBe32(cursor + 4);
    cursor += 8;
    if (trackSize > (size_t)(end - cursor)) return false;
    smf_track_t* track = &player->tracks[i];
    track->cursor = cursor;
    cursor += trackSize;
    track->end = cursor;
    if (!readNextTick(track)) return false;
  }
  return true;
}

static void advanceClock(smf_player_t* player, uint32_t tick) {
  const uint64_t scaled = (uint64_t)(tick - player->tick) * player->tempo + player->remainder;
  player->timeUs += scaled / player->division;
  player->remainder = scaled % player->division;
  player->tick = tick;
}

typedef struct {
  const uint8_t* text;
  size_t length;
} SmfTitle;

typedef enum { NO_MARK, LOOP_START, LOOP_END } LoopMark;

static LoopMark loopMark(const uint8_t* text, uint32_t length) {
  char name[10];
  size_t n = 0;
  for (uint32_t i = 0; i < length; ++i) {
    uint8_t c = text[i];
    if (c == ' ' || c == '_' || c == '-' || c == 0) continue;
    if (n == sizeof(name) - 1) return NO_MARK;
    name[n++] = c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
  }
  name[n] = 0;
  if (!strcmp(name, "loopstart")) return LOOP_START;
  if (!strcmp(name, "loopend")) return LOOP_END;
  return NO_MARK;
}

static bool readMeta(smf_player_t* player, smf_track_t* track, SmfTitle* title, LoopMark* mark) {
  if (track->cursor == track->end) return false;
  const uint8_t type = *track->cursor++;
  uint32_t length;
  if (!readVariableLength(track, &length) || length > (size_t)(track->end - track->cursor)) {
    return false;
  }

  if (type == 0x21 && length == 1) track->port = track->cursor[0];
  if (type == 0x2F) {
    track->cursor = NULL;
    return length == 0;
  }
  // Include copyright, track, instrument and device names, but not lyrics.
  if (player->scanDevices && ((type >= 1 && type <= 4) || type == 9))
    midi_read_names(player->scanDevices, track->cursor, track->cursor + length);
  if (type == 0x03 && title != NULL) {
    const uint8_t* text = track->cursor;
    const uint8_t* end = memchr(text, 0, length);
    if (end == NULL) end = text + length;
    while (text < end && *text <= 0x20) ++text;
    while (end > text && end[-1] <= 0x20) --end;
    if (text < end) *title = (SmfTitle){.text = text, .length = end - text};
  }
  if (type == 0x06 || type == 0x01) *mark = loopMark(track->cursor, length);
  if (type == 0x51) {
    if (length != 3) return false;
    player->tempo = ((uint32_t)track->cursor[0] << 16) | readBe16(track->cursor + 1);
    if (player->tempo == 0) return false;
  }
  track->cursor += length;
  return readNextTick(track);
}

static bool canFinishUnterminatedSysEx(const smf_track_t* track) {
  if (track->cursor == track->end) return false;

  const uint8_t nextStatus = *track->cursor;
  // A channel event, new SysEx, or End of Track cannot continue this SysEx.
  // Leave F7 continuation events and ambiguous cases to the existing validation.
  return (nextStatus >= 0x80 && nextStatus <= 0xF0) ||
         (nextStatus == 0xFF && track->end - track->cursor >= 2 && track->cursor[1] == 0x2F);
}

static bool readSystemEvent(smf_player_t* player, smf_track_t* track, uint8_t status) {
  ++track->cursor;
  // KATHA.MID resumes the previous channel's running status after F0 SysEx.
  // Keep it local to this track. F7 escape events still clear it.
  if (status != 0xF0) track->runningStatus = 0;
  uint32_t length;
  if (!readVariableLength(track, &length) || length > (size_t)(track->end - track->cursor)) {
    return false;
  }

  const uint8_t* data = track->cursor;
  const uint8_t* end = data + length;
  const uint8_t* payloadEnd = end;
  const bool exclusive = status == 0xF0;
  if (exclusive) {
    if (length == 0) return false;
    // Packetization emits EOX for both complete events and recoverable legacy files.
    if (end[-1] == 0xF7) --payloadEnd;
    for (const uint8_t* byte = data; byte < payloadEnd; ++byte) {
      if (*byte & 0x80) return false;
    }
  }

  track->cursor = end;
  if (!readNextTick(track)) return false;
  if (exclusive && payloadEnd == end && !canFinishUnterminatedSysEx(track)) return false;

  if (exclusive && player->scanDevices) {
    midi_scan_sysex(player->scanDevices, data, payloadEnd - data);
    return true;  // No USB packetization during the scan.
  }
  player->systemPort = track->port;
  player->systemCursor = data;
  player->systemEnd = payloadEnd;
  player->systemExclusive = exclusive;
  player->systemStart = exclusive;
  return true;
}

static void emitSystemPacket(smf_player_t* player, smf_event_t* event) {
  event->timeUs = player->timeUs;
  event->port = player->systemPort;
  memset(event->bytes, 0, sizeof(event->bytes));
  if (!player->systemExclusive) {
    // An SMF F7 escape does not itself add a byte to the MIDI stream.
    event->bytes[0] = *player->systemCursor++;
    event->cin = event->bytes[0] == 0xF7 ? 0x05 : 0x0F;
    return;
  }

  uint8_t count = 0;
  if (player->systemStart) {
    event->bytes[count++] = 0xF0;
    player->systemStart = false;
  }
  while (count < sizeof(event->bytes) && player->systemCursor < player->systemEnd) {
    event->bytes[count++] = *player->systemCursor++;
  }
  if (player->systemCursor == player->systemEnd && count < sizeof(event->bytes)) {
    event->bytes[count++] = 0xF7;
    player->systemExclusive = false;
    event->cin = 0x04 + count;
  } else {
    event->cin = 0x04;
  }
}

static smf_result_t readEvent(smf_player_t* player, smf_event_t* event, SmfTitle* title,
                              smf_loop_t* loop) {
  while (true) {
    if (player->systemExclusive || player->systemCursor != player->systemEnd) {
      emitSystemPacket(player, event);
      return SMF_EVENT;
    }

    smf_track_t* next = NULL;
    for (uint16_t i = 0; i < player->trackCount; ++i) {
      smf_track_t* track = &player->tracks[i];
      if (track->cursor != NULL && (next == NULL || track->tick < next->tick)) next = track;
    }
    if (next == NULL) {
      if (loop) loop->valid = false;  // No matching loopEnd before EOF.
      event->timeUs = player->timeUs;
      return SMF_END;
    }
    if (next->cursor >= next->end) return SMF_INVALID;
    advanceClock(player, next->tick);

    uint8_t status = *next->cursor;
    if (status == 0xFF) {
      ++next->cursor;
      next->runningStatus = 0;
      LoopMark mark = NO_MARK;
      if (!readMeta(player, next, title, &mark)) return SMF_INVALID;
      if (loop && mark == LOOP_START && !loop->valid) {
        loop->start = *player;
        loop->valid = true;
      }
      if (loop && mark == LOOP_END && loop->valid && player->tick > loop->start.tick) {
        event->timeUs = player->timeUs;
        return SMF_END;
      }
      if (title != NULL && title->length > 0) return SMF_EVENT;
      continue;
    }
    if (status == 0xF0 || status == 0xF7) {
      if (!readSystemEvent(player, next, status)) return SMF_INVALID;
      continue;
    }
    if (status & 0x80) {
      if (status >= 0xF0) return SMF_INVALID;
      ++next->cursor;
      next->runningStatus = status;
    } else {
      status = next->runningStatus;
      if (status == 0) return SMF_INVALID;
    }

    const uint8_t type = status >> 4;
    const uint8_t dataSize = (type == 0xC || type == 0xD) ? 1 : 2;
    if (next->end - next->cursor < dataSize) return SMF_INVALID;
    event->timeUs = player->timeUs;
    event->bytes[0] = status;
    event->cin = type;
    event->port = next->port;
    event->bytes[2] = 0;
    for (uint8_t i = 0; i < dataSize; ++i) {
      const uint8_t byte = *next->cursor++;
      if (byte & 0x80) return SMF_INVALID;
      event->bytes[i + 1] = byte;
    }
    if (!readNextTick(next)) return SMF_INVALID;
    return SMF_EVENT;
  }
}

smf_result_t smf_next(smf_player_t* player, smf_event_t* event) {
  return readEvent(player, event, NULL, NULL);
}

smf_result_t smf_next_loop(smf_player_t* player, smf_event_t* event, smf_loop_t* loop) {
  return readEvent(player, event, NULL, loop);
}

void smf_scan(const smf_player_t* initial, uint32_t* devices, bool* usesBothPorts) {
  // A single linear pass per track also covers events after the first note or loopEnd.
  *devices = 0;
  unsigned ports = 0;
  smf_player_t scan = {.trackCount = 1, .division = initial->division, .scanDevices = devices};
  for (uint16_t i = 0; i < initial->trackCount; ++i) {
    scan.tracks[0] = initial->tracks[i];
    scan.tick = 0;
    smf_event_t event;
    while (smf_next(&scan, &event) == SMF_EVENT) {
      if (event.cin >= 8 && event.cin <= 14 && event.port < 2) ports |= 1u << event.port;
    }
  }
  *usesBothPorts = ports == 3;
}

size_t smf_read_title(const smf_player_t* initial, const uint8_t** text) {
  // In Format 1, later track names describe individual parts.
  smf_player_t scan = *initial;
  scan.trackCount = 1;
  smf_event_t event;
  SmfTitle title = {0};
  while (readEvent(&scan, &event, &title, NULL) == SMF_EVENT && title.length == 0) {
  }
  *text = title.text;
  return title.length;
}
