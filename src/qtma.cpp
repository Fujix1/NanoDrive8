#include "qtma.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>

#include <esp_heap_caps.h>

namespace {

constexpr uint32_t fourcc(unsigned char a, unsigned char b, unsigned char c, unsigned char d) {
  return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | d;
}

uint32_t be32(const uint8_t* data) {
  return fourcc(data[0], data[1], data[2], data[3]);
}

struct Bytes {
  const uint8_t* data;
  size_t size;

  Bytes(const uint8_t* data = nullptr, size_t size = 0) : data(data), size(size) {}

  Bytes slice(size_t offset, size_t length) const {
    if (offset > size || length > size - offset) return {};
    return {data + offset, length};
  }

  uint32_t word(size_t offset) const { return be32(data + offset); }
};

struct Atom {
  uint32_t type;
  Bytes payload;
};

bool nextAtom(Bytes& remaining, Atom& atom) {
  if (remaining.size < 8) return false;
  size_t size = remaining.word(0);
  size_t headerSize = 8;
  if (size == 1) {
    if (remaining.size < 16 || remaining.word(8) != 0) return false;
    headerSize = 16;
    size = remaining.word(12);
  } else if (size == 0) {
    size = remaining.size;
  }
  if (size < headerSize || size > remaining.size) return false;

  atom = {remaining.word(4), remaining.slice(headerSize, size - headerSize)};
  remaining = remaining.slice(size, remaining.size - size);
  return true;
}

Bytes findAtom(Bytes children, uint32_t type) {
  Atom atom;
  while (nextAtom(children, atom)) {
    if (atom.type == type) return atom.payload;
  }
  return {};
}

bool tableFits(Bytes table, size_t start, uint32_t count, size_t stride) {
  return table.size >= start && count <= (table.size - start) / stride;
}

constexpr uint8_t kNoChannel = 16;
constexpr uint32_t kMaxVlq = 0x0FFFFFFF;

struct Part {
  uint16_t id;
  uint16_t program = 0;
  uint8_t channel = kNoChannel;
};

class Parts {
 public:
  Part* find(uint16_t id) {
    for (size_t i = 0; i < size; ++i) {
      if (parts[i].id == id) return &parts[i];
    }
    return nullptr;
  }

  bool read(Bytes description) {
    if (description.size < 8 || description.word(4) != 1) return false;
    Bytes entries = description.slice(8, description.size - 8);
    Atom entry;
    if (!nextAtom(entries, entry) || entry.type != fourcc('m','u','s','i') ||
        entry.payload.size < 12) return false;

    const Bytes events = entry.payload;
    for (size_t offset = 12; offset + 4 <= events.size;) {
      const uint32_t head = events.word(offset);
      if (head == 0x60000000) break;
      const size_t words = head & 0xFFFF;
      if ((head >> 28) != 0xF || words < 2 ||
          !tableFits(events, offset, words, 4)) return false;
      const uint32_t tail = events.word(offset + (words - 1) * 4);
      if (tail >> 30 != 3 || (tail & 0xFFFF) != words) return false;

      const uint32_t subtype = (tail >> 16) & 0x3FFF;
      if (subtype == 1 || subtype == 8) {
        const uint16_t id = (head >> 16) & 0x0FFF;
        Part* part = find(id);
        if (!part) {
          if (size == 16) return false;
          part = &parts[size++];
          part->id = id;
        }
        if (subtype == 1) {  // NoteRequest ending with the GM fallback program.
          if (words != 23) return false;
          const uint32_t program = events.word(offset + (words - 2) * 4);
          if (program < 1 || program > 128) return false;
          part->program = program;
        } else {  // Original MIDI channel is one-based.
          if (words != 3) return false;
          const uint32_t channel = events.word(offset + 4);
          if (channel < 1 || channel > 16) return false;
          part->channel = channel - 1;
        }
      } else if (subtype != 10 && subtype != 11) {
        return false;
      }
      offset += words * 4;
    }

    uint32_t used = 1u << 9;  // Reserve the GM percussion channel.
    for (size_t i = 0; i < size; ++i) {
      const Part& part = parts[i];
      if (part.program == 0) return false;
      if (part.channel == kNoChannel) continue;
      if (used & (1u << part.channel)) return false;
      used |= 1u << part.channel;
    }
    for (size_t i = 0; i < size; ++i) {
      Part& part = parts[i];
      if (part.channel != kNoChannel) continue;
      uint8_t channel = 0;
      while (channel < kNoChannel && (used & (1u << channel))) ++channel;
      if (channel == kNoChannel) return false;
      part.channel = channel;
      used |= 1u << channel;
    }
    return size != 0;
  }

  Part parts[16];
  size_t size = 0;
};

struct Event {
  uint32_t tick;
  uint32_t order;  // Same-tick priority followed by original event order.
  uint8_t status;
  uint8_t first;
  uint8_t second;
};

class Events {
 public:
  explicit Events(size_t capacity)
      : data(static_cast<Event*>(heap_caps_malloc(capacity * sizeof(Event),
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
             heap_caps_free),
        capacity(capacity) {}

  bool add(uint32_t tick, uint32_t priority, uint8_t status, uint8_t first, uint8_t second = 0) {
    if (size == capacity) return false;
    new (data.get() + size) Event{tick, (priority << 30) | uint32_t(size), status, first, second};
    ++size;
    return true;
  }

  std::unique_ptr<Event, decltype(&heap_caps_free)> data;
  size_t size = 0;
 private:
  size_t capacity;
};

bool addNote(Events& events, uint8_t channel, uint32_t tick, uint32_t endTick,
             uint8_t pitch, uint8_t velocity, uint32_t length) {
  if (pitch >= 128 || length > endTick - tick) return false;
  if (velocity == 0) return events.add(tick, 1, 0x80 | channel, pitch);
  return events.add(tick, 3, 0x90 | channel, pitch, velocity) &&
         events.add(tick + length, length ? 1 : 3, 0x80 | channel, pitch);
}

bool addController(Events& events, uint8_t channel, uint32_t tick,
                   uint8_t control, int32_t fixedValue) {
  switch (control) {
    case 10: {  // QT pan uses 256..512, with 384 at the center.
      const int pan = std::max(0, std::min(256, int(fixedValue) - 256));
      return events.add(tick, 2, 0xB0 | channel, 10, (pan * 127 + 128) / 256);
    }
    case 32: {  // QT pitch bend is in 8.8 semitones; GM defaults to a two-semitone range.
      const int bend = std::max(0, std::min(16383, 8192 + int(fixedValue) * 16));
      return events.add(tick, 2, 0xE0 | channel, bend & 0x7F, bend >> 7);
    }
    case 33:
      return events.add(tick, 2, 0xD0 | channel, std::max(0, int(fixedValue) / 256));
    case 1: case 2: case 4: case 7: case 8: case 11:
    case 16: case 17: case 18: case 19:
    case 64: case 66: case 67: case 80: case 81: case 82: case 83:
    case 91: case 92: case 93: case 94: case 95:
      return events.add(tick, 2, 0xB0 | channel, control, std::max(0, int(fixedValue) / 256));
    default:
      return false;
  }
}

bool readSample(Bytes sample, Parts& parts, Events& events, uint32_t tick,
                uint32_t sampleEnd, uint32_t mediaEnd) {
  if (sample.size % 4 != 0) return false;
  for (size_t offset = 0; offset < sample.size;) {
    const uint32_t word = sample.word(offset);
    offset += 4;
    const uint8_t type = word >> 28;
    if (type < 2) {
      const uint32_t rest = word & 0x00FFFFFF;
      if (rest > sampleEnd - tick) return false;
      tick += rest;
      continue;
    }
    if (type == 6 || type == 7) {
      const uint8_t marker = word >> 16;
      // The tail after an end marker can contain tune-difference data for seeking.
      if (marker == 0) return tick <= sampleEnd;
      if (marker > 2) return false;
      continue;
    }
    const uint16_t id = type == 9 ? (word >> 16) & 0x0FFF : (word >> 24) & 0x1F;
    const Part* part = parts.find(id);
    if (!part) return false;

    if (type == 2 || type == 3) {
      const uint8_t pitch = ((word >> 18) & 0x3F) + 32;
      if (!addNote(events, part->channel, tick, mediaEnd, pitch, (word >> 11) & 0x7F,
                   word & 0x7FF)) return false;
    } else if (type == 4 || type == 5) {
      const int32_t unsignedValue = word & 0xFFFF;
      const int32_t value = unsignedValue >= 0x8000 ? unsignedValue - 0x10000 : unsignedValue;
      if (!addController(events, part->channel, tick, word >> 16, value)) return false;
    } else if (type == 9) {
      if (sample.size - offset < 4) return false;
      const uint32_t tail = sample.word(offset);
      offset += 4;
      uint16_t pitch = word & 0x7FFF;
      if (pitch >= 128) {
        if (pitch & 0xFF) return false;
        pitch >>= 8;
      }
      if (tail >> 30 != 2 ||
          !addNote(events, part->channel, tick, mediaEnd, pitch, (tail >> 22) & 0x7F,
                   tail & 0x3FFFFF)) return false;
    } else {
      return false;
    }
  }
  return false;
}

struct SampleTables {
  Bytes sizes;
  Bytes times;
  Bytes chunks;
  Bytes offsets;
  uint32_t count;
  uint32_t defaultSize;
  uint32_t timeEntries;
  uint32_t chunkEntries;
  uint32_t chunkCount;

  bool read(Bytes table) {
    sizes = findAtom(table, fourcc('s','t','s','z'));
    times = findAtom(table, fourcc('s','t','t','s'));
    chunks = findAtom(table, fourcc('s','t','s','c'));
    offsets = findAtom(table, fourcc('s','t','c','o'));
    if (sizes.size < 12 || times.size < 8 || chunks.size < 8 || offsets.size < 8 ||
        sizes.word(0) != 0 || times.word(0) != 0 || chunks.word(0) != 0 || offsets.word(0) != 0) {
      return false;
    }

    defaultSize = sizes.word(4);
    count = sizes.word(8);
    timeEntries = times.word(4);
    chunkEntries = chunks.word(4);
    chunkCount = offsets.word(4);
    return count != 0 && timeEntries != 0 && chunkEntries != 0 && chunkCount != 0 &&
           (defaultSize != 0 || tableFits(sizes, 12, count, 4)) &&
           tableFits(times, 8, timeEntries, 8) && tableFits(chunks, 8, chunkEntries, 12) &&
           tableFits(offsets, 8, chunkCount, 4);
  }
};

bool readSamples(Bytes file, Bytes mediaData, const SampleTables& tables, Parts& parts,
                 Events& events, uint32_t mediaDuration) {
  uint32_t timeIndex = 0;
  uint32_t remainingTimes = 0;
  uint32_t delta = 0;
  uint32_t chunkIndex = 0;
  uint32_t samplesInChunk = 0;
  uint32_t sampleIndex = 0;
  uint32_t tick = 0;
  size_t remainingMediaBytes = mediaData.size;

  for (uint32_t chunk = 1; chunk <= tables.chunkCount; ++chunk) {
    if (chunkIndex < tables.chunkEntries) {
      const size_t entry = 8 + size_t(chunkIndex) * 12;
      const uint32_t first = tables.chunks.word(entry);
      if (first < chunk) return false;
      if (first == chunk) {
        samplesInChunk = tables.chunks.word(entry + 4);
        if (tables.chunks.word(entry + 8) != 1) return false;
        ++chunkIndex;
      }
    }
    if (samplesInChunk == 0 || samplesInChunk > tables.count - sampleIndex) return false;

    size_t offset = tables.offsets.word(8 + size_t(chunk - 1) * 4);
    const size_t mediaOffset = mediaData.data - file.data;
    if (offset < mediaOffset || offset - mediaOffset > mediaData.size) return false;
    offset -= mediaOffset;
    for (uint32_t i = 0; i < samplesInChunk; ++i, ++sampleIndex) {
      if (remainingTimes == 0) {
        if (timeIndex == tables.timeEntries) return false;
        const size_t entry = 8 + size_t(timeIndex++) * 8;
        remainingTimes = tables.times.word(entry);
        delta = tables.times.word(entry + 4);
        if (remainingTimes == 0) return false;
      }
      --remainingTimes;

      const size_t length = tables.defaultSize != 0
                                ? tables.defaultSize : tables.sizes.word(12 + size_t(sampleIndex) * 4);
      if (length == 0 || length > remainingMediaBytes ||
          length > mediaData.size - offset || delta > mediaDuration - tick) return false;
      const Bytes sample = mediaData.slice(offset, length);
      if (!readSample(sample, parts, events, tick, tick + delta, mediaDuration)) return false;
      offset += length;
      remainingMediaBytes -= length;
      tick += delta;
    }
  }
  return sampleIndex == tables.count && timeIndex == tables.timeEntries && remainingTimes == 0 &&
         chunkIndex == tables.chunkEntries && tick == mediaDuration;
}

bool hasSimpleEdit(Bytes movie, Bytes track, uint32_t scale, uint32_t duration) {
  const Bytes edits = findAtom(track, fourcc('e','d','t','s'));
  if (!edits.data) return true;
  const Bytes edit = findAtom(edits, fourcc('e','l','s','t'));
  const Bytes mvhd = findAtom(movie, fourcc('m','v','h','d'));
  if (mvhd.size < 16 || mvhd.data[0] != 0 || edit.size != 20 || edit.data[0] != 0 ||
      edit.word(4) != 1 || edit.word(12) != 0 || edit.word(16) != 0x10000) return false;
  const uint32_t movieScale = mvhd.word(12);
  return movieScale != 0 && uint64_t(edit.word(8)) * scale == uint64_t(duration) * movieScale;
}

struct SmfWriter {
  uint8_t* data;
  size_t capacity;
  size_t used = 0;

  SmfWriter(uint8_t* data, size_t capacity) : data(data), capacity(capacity) {}

  bool append(const uint8_t* bytes, size_t size) {
    if (size > capacity - used) return false;
    std::memcpy(data + used, bytes, size);
    used += size;
    return true;
  }

  bool delta(uint32_t value) {
    uint8_t bytes[4];
    size_t index = sizeof(bytes) - 1;
    bytes[index] = value & 0x7F;
    while ((value >>= 7) != 0) bytes[--index] = 0x80 | (value & 0x7F);
    return append(bytes + index, sizeof(bytes) - index);
  }
};

void writeBe32(uint8_t* dest, uint32_t value) {
  dest[0] = value >> 24;
  dest[1] = value >> 16;
  dest[2] = value >> 8;
  dest[3] = value;
}

bool writeSmf(SmfWriter& writer, Events& events, uint32_t scale, uint32_t duration, Bytes title) {
  const uint8_t header[] = {
      'M','T','h','d', 0,0,0,6, 0,0, 0,1, uint8_t(scale >> 8), uint8_t(scale),
      'M','T','r','k', 0,0,0,0,
  };
  const uint8_t tempo[] = {0, 0xFF, 0x51, 3, 0x0F, 0x42, 0x40};  // 1 second per quarter note.
  const uint8_t titleEvent[] = {0, 0xFF, 0x03};
  if (!writer.append(header, sizeof(header))) return false;
  if (title.size != 0 && (!writer.append(titleEvent, sizeof(titleEvent)) ||
                         !writer.delta(title.size) || !writer.append(title.data, title.size))) {
    return false;
  }
  if (!writer.append(tempo, sizeof(tempo))) return false;

  Event* first = events.data.get();
  std::sort(first, first + events.size, [](const Event& a, const Event& b) {
    return a.tick == b.tick ? a.order < b.order : a.tick < b.tick;
  });
  uint32_t tick = 0;
  for (size_t i = 0; i < events.size; ++i) {
    const Event& event = first[i];
    const uint8_t type = event.status >> 4;
    const uint8_t bytes[] = {event.status, event.first, event.second};
    if (!writer.delta(event.tick - tick) ||
        !writer.append(bytes, (type == 0xC || type == 0xD) ? 2 : 3)) return false;
    tick = event.tick;
  }
  const uint8_t end[] = {0xFF, 0x2F, 0};
  if (!writer.delta(duration - tick) || !writer.append(end, sizeof(end))) return false;
  writeBe32(writer.data + 18, writer.used - sizeof(header));
  return true;
}

}  // namespace

esp_err_t qtma_to_smf(uint8_t* cache, size_t* size, size_t capacity, bool* detected) {
  *detected = false;
  if (*size > capacity) return ESP_ERR_INVALID_SIZE;
  const Bytes file{cache, *size};
  const Bytes movie = findAtom(file, fourcc('m','o','o','v'));
  if (!movie.data) return ESP_ERR_INVALID_RESPONSE;

  Bytes selectedTrack;
  Bytes media;
  Bytes children = movie;
  Atom child;
  while (nextAtom(children, child)) {
    if (child.type != fourcc('t','r','a','k')) continue;
    const Bytes candidate = findAtom(child.payload, fourcc('m','d','i','a'));
    const Bytes handler = findAtom(candidate, fourcc('h','d','l','r'));
    if (handler.size < 12 || handler.word(8) != fourcc('m','u','s','i')) continue;
    if (*detected) return ESP_ERR_NOT_SUPPORTED;
    *detected = true;
    selectedTrack = child.payload;
    media = candidate;
  }
  if (!*detected) return ESP_ERR_NOT_SUPPORTED;

  const Bytes timing = findAtom(media, fourcc('m','d','h','d'));
  if (timing.size < 20 || timing.data[0] != 0) return ESP_ERR_NOT_SUPPORTED;
  const uint32_t scale = timing.word(12);
  const uint32_t duration = timing.word(16);
  if (scale == 0 || scale > 32767 || duration > kMaxVlq ||
      !hasSimpleEdit(movie, selectedTrack, scale, duration)) return ESP_ERR_NOT_SUPPORTED;

  const Bytes minf = findAtom(media, fourcc('m','i','n','f'));
  const Bytes table = findAtom(minf, fourcc('s','t','b','l'));
  SampleTables tables;
  Parts parts;
  if (!tables.read(table) || !parts.read(findAtom(table, fourcc('s','t','s','d')))) {
    return ESP_ERR_NOT_SUPPORTED;
  }

  const Bytes mediaData = findAtom(file, fourcc('m','d','a','t'));
  if (!mediaData.data || tables.count > mediaData.size / 4) return ESP_ERR_INVALID_RESPONSE;
  // One QT word can produce at most two MIDI events, plus the initial programs.
  Events events(mediaData.size / 2 + parts.size);
  if (!events.data) return ESP_ERR_NO_MEM;
  for (size_t i = 0; i < parts.size; ++i) {
    const Part& part = parts.parts[i];
    if (!events.add(0, 0, 0xC0 | part.channel, part.program - 1)) return ESP_ERR_INVALID_SIZE;
  }
  if (!readSamples(file, mediaData, tables, parts, events, duration)) return ESP_ERR_INVALID_RESPONSE;

  const Bytes userData = findAtom(movie, fourcc('u','d','t','a'));
  const Bytes name = findAtom(userData, fourcc(0xA9,'n','a','m'));
  uint8_t title[255];
  size_t titleSize = 0;
  if (name.size >= 4) {
    const size_t length = (uint16_t(name.data[0]) << 8) | name.data[1];
    if (length <= name.size - 4 && length <= sizeof(title)) {
      titleSize = length;
      std::memcpy(title, name.data + 4, titleSize);
    }
  }

  // The event list owns the decoded data, so the original cache can now be reused.
  SmfWriter writer(cache, capacity);
  if (!writeSmf(writer, events, scale, duration, {title, titleSize})) return ESP_ERR_INVALID_SIZE;
  *size = writer.used;
  return ESP_OK;
}
