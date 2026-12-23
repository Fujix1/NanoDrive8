#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void midi_read_names(uint32_t* devices, const uint8_t* text, const uint8_t* end);
void midi_read_model(uint32_t* devices, uint8_t maker, uint8_t model);
// SysEx payload without F0 and F7.
void midi_read_sysex(uint32_t* devices, const uint8_t* data, size_t size);
// SMF-specific GS generation hints, separate from Z-MUSIC detection.
void midi_scan_sysex(uint32_t* devices, const uint8_t* data, size_t size);
bool midi_is_la_only(uint32_t devices);
const char* midi_device_name(uint32_t devices, unsigned index);

#ifdef __cplusplus
}
#endif