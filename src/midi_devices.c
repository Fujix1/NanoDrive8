#include "midi_devices.h"
#include <stdbool.h>

enum { MIDI_GS = 1, MIDI_LA = 2, MIDI_U220 = 4, MIDI_M1 = 8, MIDI_GM = 16, MIDI_GM2 = 32, MIDI_XG = 64 };

static const struct {
  const char* name;
  unsigned family;
} midi_devices[] = {
    {"SC-55mkII", MIDI_GS}, {"SC-55", MIDI_GS}, {"SC-88Pro", MIDI_GS},
    {"SC-88", MIDI_GS}, {"MT-32", MIDI_LA}, {"CM-32L", MIDI_LA}, {"CM-64", MIDI_LA},
    {"U-220", MIDI_U220}, {"Korg M1", MIDI_M1},
};

static bool ascii_word(uint8_t c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static uint8_t ascii_upper(uint8_t c) {
  return c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c;
}

static bool midi_name_matches(const uint8_t* text, const uint8_t* end, const char* name) {
  for (; *name; ++name) {
    if (*name == '-' && (text == end || *text != '-')) continue;
    if (text == end || ascii_upper(*text++) != ascii_upper((uint8_t)*name)) return false;
  }
  return text == end || !ascii_word(*text);
}

void midi_read_names(uint32_t* devices, const uint8_t* text, const uint8_t* end) {
  bool previous_word = false;
  while (text < end) {
    const uint8_t c = *text;
    if (!previous_word && ascii_word(c)) {
      for (unsigned i = 0; i < sizeof(midi_devices) / sizeof(midi_devices[0]); ++i) {
        if (midi_name_matches(text, end, midi_devices[i].name)) *devices |= 1u << (8 + i);
      }
    }
    previous_word = ascii_word(c);
    ++text;
    if (text < end && ((c >= 0x81 && c <= 0x9f) || (c >= 0xe0 && c <= 0xfc))) ++text;
  }
}

void midi_read_model(uint32_t* devices, uint8_t maker, uint8_t model) {
  if (maker == 0x43 && model == 0x4c) *devices |= MIDI_XG;
  if (maker == 0x41) {  // Roland
    if (model == 0x42) *devices |= MIDI_GS;
    else if (model == 0x16) *devices |= MIDI_LA;
    else if (model == 0x2b) *devices |= MIDI_U220;
  } else if (maker == 0x42 && model == 0x19) {  // Korg
    *devices |= MIDI_M1;
  }
}

void midi_read_sysex(uint32_t* devices, const uint8_t* data, size_t size) {
  if (size < 4) return;
  if (data[0] == 0x7e && size == 4 && data[2] == 0x09) {
    if (data[3] == 1) *devices |= MIDI_GM;
    if (data[3] == 3) *devices |= MIDI_GM2;
    return;
  }
  if (data[0] == 0x43 && ((data[1] & 0xf0) != 0x10 || size < 7)) return;
  midi_read_model(devices, data[0], data[2]);
}

bool midi_is_la_only(uint32_t devices) {
  unsigned families = devices & 0xff;
  for (unsigned i = 0; i < sizeof(midi_devices) / sizeof(midi_devices[0]); ++i) {
    if (devices & (1u << (8 + i))) families |= midi_devices[i].family;
  }
  return families == MIDI_LA;
}

const char* midi_device_name(uint32_t devices, unsigned index) {
  // Low byte stores families, upper bits store explicit device names.
  unsigned families = devices & 0xff;
  for (unsigned i = 0; i < sizeof(midi_devices) / sizeof(midi_devices[0]); ++i) {
    if (!(devices & (1u << (8 + i)))) continue;
    families &= ~midi_devices[i].family;
    if (index-- == 0) return midi_devices[i].name;
  }
  // SysEx のモデル ID が共通の機種はシリーズ名で表示する。
  if ((families & MIDI_GS) && index-- == 0) return "SC-55系 (GS)";
  if ((families & MIDI_LA) && index-- == 0) return "MT-32系";
  if ((families & MIDI_U220) && index-- == 0) return "U-220系";
  if ((families & MIDI_M1) && index-- == 0) return "Korg M1系";
  if ((families & MIDI_XG) && index-- == 0) return "XG";
  // GM System On often precedes a more specific initialization.
  if (!(families & ~(MIDI_GM | MIDI_GM2)) && !(devices >> 8) && index == 0) {
    if (families & MIDI_GM2) return "GM2";
    if (families & MIDI_GM) return "GM";
  }
  return NULL;
}
