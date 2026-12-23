#include "otg.h"

#include <errno.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <usb/usb_helpers.h>
#include <usb/usb_host.h>

#include "midi_devices.h"
#include "qtma.h"
#include "smf.h"

extern const char* otg_mount_sd(void);
extern void otg_decode_title(const uint8_t* text, size_t length, char* dest, size_t capacity);

enum { MIDI_CACHE_SIZE = 256 * 1024, MIDI_PATH_CAPACITY = 512 };
enum { MIDI_STREAM_PACKETS = 256, MIDI_STREAM_MASK = MIDI_STREAM_PACKETS - 1 };
// USB completion only acknowledges the adapter, not its serial output.
// Keep at most four USB-MIDI events plus one millisecond of DIN data queued.
enum { MIDI_TRANSFER_LIMIT = 16, MIDI_BYTE_US = 320, MIDI_LEAD_US = 1000 };

typedef struct {
  uint8_t bytes[3], count, status;
  bool sysex;
} MidiByteStream;

typedef struct {
  const uint8_t* data;
  size_t size;
  bool quickTime;
  bool usesBothPorts;
  uint32_t midiDevices;
  char title[OTG_TITLE_CAPACITY];
} MidiFile;

enum { MIDI_CHANNELS = 16, OUTPUT_CHANNELS = 2 * MIDI_CHANNELS };
typedef struct {
  uint8_t original, sent;
  bool used;
} ChannelVolume;

typedef struct {
  ChannelVolume channels[OUTPUT_CHANNELS];
  int64_t startUs, nextUs;
  uint32_t durationUs;
  uint8_t gain;
  bool updating;
} MidiFade;

typedef struct {
  otg_status_t status;
  MidiFile file;
  uint8_t* cache;
  size_t cacheCapacity;
  char cachePath[MIDI_PATH_CAPACITY];
  char title[OTG_TITLE_CAPACITY];
  uint32_t trackNumber;
  uint32_t trackCount;
  bool quickTime;
  esp_err_t fileError;
  bool loading;
  smf_player_t player;
  smf_loop_t loop;
  smf_event_t event;
  smf_result_t next;
  int64_t startedAt;

  usb_transfer_t* transfer;
  usb_host_client_handle_t outputClient;
  uint16_t packetSize;
  int64_t dinReadyAt;
  bool outputReady;
  bool streamActive;
  bool streamLaOnly;
  bool streamTick;
  bool streamSetup;
  uint8_t (*streamPackets)[4];
  // [streamTail, streamHead) can be sent. [streamHead, streamWrite) holds this tick's controls.
  unsigned streamHead, streamTail, streamWrite;
  MidiByteStream stream;
  uint8_t gsResetPart;
  bool pending;
  bool submitted;
  int64_t lastSubmit;

  uint16_t loopLimit, fadeMs, passes;
  MidiFade fade;
  uint32_t restoreMask;
  smf_port_mode_t portMode, nextPortMode;
  bool dualCable;
  uint8_t sysexCable;
  uint8_t silenceEnd;
  bool sentCableB;
  uint8_t restoreVolume[OUTPUT_CHANNELS];
  bool sentMidi;
  bool sysexOpen;
  bool finishSysex;
  uint8_t silenceChannel;
  uint8_t silenceStep;
  bool displayResetRequested;
  bool sendingDisplayReset;
  bool mt32ResetRequested;
  uint8_t mt32ResetPacket;
  int64_t mt32ReadyAt;
} Midi;

static Midi midi = {
    .status = {.state = OTG_STATE_STARTING},
    .startedAt = -1,
};
static StaticSemaphore_t midiLockStorage;
static SemaphoreHandle_t midiLock;
static uint32_t midiConnection;

static SemaphoreHandle_t lockMidi(void) {
  SemaphoreHandle_t lock = __atomic_load_n(&midiLock, __ATOMIC_ACQUIRE);
  if (lock != NULL) xSemaphoreTake(lock, portMAX_DELAY);
  return lock;
}

uint32_t otg_midi_connection(void) {
  return __atomic_load_n(&midiConnection, __ATOMIC_ACQUIRE);
}

static void setOutputReady(Midi* self, bool ready) {
  if (self->outputReady == ready) return;
  self->outputReady = ready;
  self->displayResetRequested = false;
  self->sendingDisplayReset = false;
  __atomic_add_fetch(&midiConnection, 1, __ATOMIC_RELEASE);
}

static void clearMidiStream(Midi* self) {
  self->streamActive = false;
  self->gsResetPart = 0;
  self->streamLaOnly = false;
  self->streamTick = false;
  self->streamHead = self->streamTail = self->streamWrite = 0;
  self->stream = (MidiByteStream){0};
}

// Only packEvents (SMF) feeds this state. The separate Z-MUSIC stream never does.
// All access is serialized by midiLock, including the display task's snapshot.
typedef struct {
  uint32_t keys[4];
  uint8_t volume, expression, pan, peak, note;
} SmfVisualChannel;

static SmfVisualChannel visualChannels[MIDI_CHANNELS];

static void clearVisualNotes(SmfVisualChannel* ch) {
  memset(ch->keys, 0, sizeof(ch->keys));
  ch->peak = 0;
}

static void resetSmfVisual(void) {
  for (int i = 0; i < MIDI_CHANNELS; ++i) {
    visualChannels[i] = (SmfVisualChannel){
        .volume = 100, .expression = 127, .pan = 64, .note = 0xff};
  }
}

static void trackSmfEvent(const smf_event_t* event) {
  SmfVisualChannel* ch = &visualChannels[event->bytes[0] & 15];
  const uint8_t key = event->bytes[1], value = event->bytes[2];
  if (event->cin == 8 || event->cin == 9) {
    const uint32_t bit = 1u << (key & 31);
    if (event->cin == 8 || !value) {
      ch->keys[key / 32] &= ~bit;
    } else {
      ch->keys[key / 32] |= bit;
      ch->note = key;
      // Match the other Visual meters: latch the strongest attack until the next frame.
      const uint32_t full = 127u * 127 * 127;
      const uint32_t strength = (uint32_t)value * ch->volume * ch->expression;
      const uint8_t level = (strength * 15 + full - 1) / full;
      if (level > ch->peak) ch->peak = level;
    }
  } else if (event->cin == 11) {
    switch (key) {
      case 7: ch->volume = value; break;
      case 10: ch->pan = value; break;
      case 11: ch->expression = value; break;
      case 121: ch->expression = 127; break;
      case 120:
      case 123:
      case 124:
      case 125:
      case 126:
      case 127: clearVisualNotes(ch); break;
    }
  }
}

static void requestSilence(Midi* self, bool finishSysex) {
  for (int i = 0; i < MIDI_CHANNELS; ++i) clearVisualNotes(&visualChannels[i]);
  self->finishSysex = finishSysex && self->sysexOpen;
  if (self->sentMidi) {
    if (self->silenceChannel >= self->silenceEnd) self->silenceEnd = MIDI_CHANNELS;
    if (self->sentCableB) self->silenceEnd = OUTPUT_CHANNELS;
    self->sentCableB = false;
    self->silenceChannel = 0;
    self->silenceStep = 0;
    self->sentMidi = false;
  }
}

static void endPass(Midi* self) {
  // Multiple closes can precede a single USB transfer. Preserve pending restores.
  for (unsigned ch = 0; ch < OUTPUT_CHANNELS; ++ch) {
    const ChannelVolume* v = &self->fade.channels[ch];
    if (v->used && v->sent != v->original) {
      self->restoreMask |= 1u << ch;
      self->restoreVolume[ch] = v->original;
    }
  }
  self->fade = (MidiFade){0};
  requestSilence(self, false);
}

static void resetMidiOutput(Midi* self) {
  resetSmfVisual();
  self->passes = 0;
  endPass(self);
  clearMidiStream(self);
}

static void rewindMidi(Midi* self) {
  resetSmfVisual();
  self->mt32ResetRequested = false;
  self->loop.valid = false;
  self->passes = 0;
  self->startedAt = -1;
  self->status.positionUs = 0;
  self->status.playback = OTG_PLAYBACK_UNAVAILABLE;
  if (self->file.data == NULL) return;

  // The file header and first event were checked when it was opened.
  smf_start(&self->player, self->file.data, self->file.size);
  self->next = smf_next_loop(&self->player, &self->event, &self->loop);
  self->displayResetRequested = self->outputReady && midi_is_la_only(self->file.midiDevices);
  if (self->outputReady) self->status.playback = OTG_PLAYBACK_READY;
}

// Called with the MIDI lock held. The USB transfer owns its outgoing bytes.
static void discardMidiFile(Midi* self) {
  resetMidiOutput(self);
  self->file = (MidiFile){0};
  memset(&self->player, 0, sizeof(self->player));
  self->event = (smf_event_t){0};
  self->next = SMF_END;
  self->cachePath[0] = '\0';
  rewindMidi(self);
}

static esp_err_t openMidi(MidiFile* file) {
  smf_player_t player;
  smf_event_t event = {0};
  if (!smf_start(&player, file->data, file->size)) return ESP_ERR_INVALID_RESPONSE;
  const uint8_t* text;
  smf_scan(&player, &file->midiDevices, &file->usesBothPorts);
  const size_t length = smf_read_title(&player, &text);
  if (length > 0) {
    char title[OTG_TITLE_CAPACITY];
    otg_decode_title(text, length, title, sizeof(title));
    if (title[0] != '\0') strcpy(file->title, title);
  }

  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return ESP_ERR_INVALID_STATE;
  resetMidiOutput(&midi);
  midi.loop.valid = false;
  const smf_result_t next = smf_next_loop(&player, &event, &midi.loop);
  if (next == SMF_INVALID) {
    xSemaphoreGive(lock);
    return ESP_ERR_INVALID_RESPONSE;
  }
  midi.portMode = midi.nextPortMode;
  midi.file = *file;
  midi.displayResetRequested = midi.outputReady && midi_is_la_only(file->midiDevices);
  midi.player = player;
  midi.event = event;
  midi.next = next;
  midi.startedAt = -1;
  midi.status.positionUs = 0;
  midi.status.playback = midi.outputReady ? OTG_PLAYBACK_READY : OTG_PLAYBACK_UNAVAILABLE;
  xSemaphoreGive(lock);
  return ESP_OK;
}

static void playMidi(Midi* self) {
  if (!self->outputReady || self->file.data == NULL || self->fileError != ESP_OK ||
      self->status.playback == OTG_PLAYBACK_PLAYING)
    return;
  if (self->status.playback == OTG_PLAYBACK_DONE || self->status.playback == OTG_PLAYBACK_ERROR) {
    resetMidiOutput(self);
    rewindMidi(self);
  }
  if (self->status.playback == OTG_PLAYBACK_READY)
    self->mt32ResetRequested = midi_is_la_only(self->file.midiDevices);
  self->status.playback = OTG_PLAYBACK_PLAYING;
}

static void pauseMidi(Midi* self) {
  if (self->status.playback != OTG_PLAYBACK_PLAYING) return;

  if (self->startedAt >= 0) self->status.positionUs = esp_timer_get_time() - self->startedAt;
  self->startedAt = -1;
  self->status.playback = OTG_PLAYBACK_PAUSED;
  requestSilence(self, true);
}

static void publishStatus(otg_status_t status) {
  SemaphoreHandle_t lock = lockMidi();
  midi.status = status;
  xSemaphoreGive(lock);
}

typedef struct {
  usb_device_handle_t device;
  bool detached;
  bool scanRequested;
} DeviceEvents;

static void onDeviceEvent(const usb_host_client_event_msg_t* event, void* arg) {
  DeviceEvents* events = arg;
  if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
    events->scanRequested = true;
  } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
             events->device == event->dev_gone.dev_hdl) {
    events->detached = true;
    SemaphoreHandle_t lock = lockMidi();
    setOutputReady(&midi, false);
    clearMidiStream(&midi);
    midi.status = (otg_status_t){.state = OTG_STATE_DETACHED};
    xSemaphoreGive(lock);
  }
}

static void pumpHost(usb_host_client_handle_t client, TickType_t waitTicks) {
  uint32_t eventFlags = 0;
  usb_host_lib_handle_events(waitTicks, &eventFlags);
  usb_host_client_handle_events(client, 0);
}

typedef struct {
  uint8_t interfaceNumber;
  uint8_t endpoint;
  bool dualCable;
  uint16_t packetSize;
} MidiOutput;

// USB-MIDI 1.0 class-specific OUT endpoint: jack list order defines cable numbers.
static bool hasTwoMidiCables(const usb_config_desc_t* config, const usb_ep_desc_t* ep) {
  const uint8_t* p = (const uint8_t*)ep + ep->bLength;
  const uint8_t* end = (const uint8_t*)config + config->wTotalLength;
  while (end - p >= 2 && p[0] >= 2 && p[0] <= end - p) {
    if (p[1] == 0x04 || p[1] == 0x05) break;  // Next interface or endpoint.
    if (p[1] == 0x25 && p[0] >= 6 && p[2] == 1)
      return p[3] >= 2 && p[3] <= p[0] - 4 && p[4] != p[5];
    p += p[0];
  }
  return false;
}

static smf_port_mode_t effectivePort(const Midi* self) {
  // Fall back for this song only. Keep the B preference for the next A/B file.
  if (self->portMode == SMF_PORT_B && !self->file.usesBothPorts) return SMF_PORT_A;
  return self->portMode == SMF_PORT_AUTO && !self->dualCable ? SMF_PORT_A : self->portMode;
}

static esp_err_t identifyMidiPorts(usb_device_handle_t device, otg_status_t* connected,
                                   MidiOutput* output) {
  const usb_config_desc_t* config = NULL;
  const esp_err_t error = usb_host_get_active_config_descriptor(device, &config);
  if (error != ESP_OK) return error;

  const bool isUmOne = connected->vendorId == 0x0582 && connected->productId == 0x012A;
  bool hasMidiInterface = false;
  bool hasMidiIn = false;
  for (int number = 0; number < config->bNumInterfaces; ++number) {
    int offset = 0;
    // USB MIDI 2.0 devices expose their MIDI 1.0 compatibility interface at alternate 0.
    const usb_intf_desc_t* interface = usb_parse_interface_descriptor(config, number, 0, &offset);
    if (interface == NULL) continue;
    const bool midiStreaming =
        interface->bInterfaceClass == USB_CLASS_AUDIO && interface->bInterfaceSubClass == 0x03;
    // UM-ONE (0582:012A) uses USB-MIDI packets on interface 0 in vendor mode.
    if (!midiStreaming && !(isUmOne && number == 0)) continue;

    hasMidiInterface = true;
    for (int i = 0; i < interface->bNumEndpoints; ++i) {
      int endpointOffset = offset;
      const usb_ep_desc_t* endpoint = usb_parse_endpoint_descriptor_by_index(
          interface, i, config->wTotalLength, &endpointOffset);
      if (endpoint == NULL) break;
      const uint8_t type = USB_EP_DESC_GET_XFERTYPE(endpoint);
      const uint16_t packetSize = USB_EP_DESC_GET_MPS(endpoint);
      if ((type != USB_TRANSFER_TYPE_BULK && type != USB_TRANSFER_TYPE_INTR) ||
          USB_EP_DESC_GET_EP_NUM(endpoint) == 0 || packetSize < 4) {
        continue;
      }
      if (USB_EP_DESC_GET_EP_DIR(endpoint)) {
        hasMidiIn = true;
      } else if (output->endpoint == 0) {
        output->interfaceNumber = interface->bInterfaceNumber;
        output->endpoint = endpoint->bEndpointAddress;
        output->packetSize = packetSize;
        output->dualCable = midiStreaming && hasTwoMidiCables(config, endpoint);
      }
    }
  }

  if (output->endpoint != 0) {
    connected->device = hasMidiIn ? OTG_DEVICE_MIDI_IN_OUT : OTG_DEVICE_MIDI_OUT;
  } else if (hasMidiIn) {
    connected->device = OTG_DEVICE_MIDI_IN;
  } else {
    connected->device = hasMidiInterface ? OTG_DEVICE_MIDI_NO_OUT : OTG_DEVICE_OTHER;
  }
  return ESP_OK;
}

static void onTransferComplete(usb_transfer_t* completed) {
  Midi* self = completed->context;
  self->pending = false;
}

static esp_err_t initTransfer(Midi* self, usb_device_handle_t device, const MidiOutput* port) {
  const uint16_t limit = port->packetSize < MIDI_TRANSFER_LIMIT ? port->packetSize : MIDI_TRANSFER_LIMIT;
  const esp_err_t result = usb_host_transfer_alloc(limit, 0, &self->transfer);
  if (result != ESP_OK) return result;

  self->packetSize = limit;
  self->dinReadyAt = 0;
  self->transfer->device_handle = device;
  self->transfer->bEndpointAddress = port->endpoint;
  self->transfer->context = self;
  self->transfer->callback = onTransferComplete;
  return ESP_OK;
}

static bool submitTransfer(Midi* self, int bytes, int64_t now) {
  self->transfer->num_bytes = bytes;
  self->pending = usb_host_transfer_submit(self->transfer) == ESP_OK;
  self->submitted = self->pending;
  self->lastSubmit = now;
  return self->pending;
}

static void cancelTransfer(Midi* self) {
  if (!self->pending) return;
  usb_transfer_t* transfer = self->transfer;
  usb_host_endpoint_halt(transfer->device_handle, transfer->bEndpointAddress);
  usb_host_endpoint_flush(transfer->device_handle, transfer->bEndpointAddress);
}

static void appendPacket(Midi* self, int* bytes, uint8_t cin, uint8_t a, uint8_t b, uint8_t c) {
  uint8_t* packet = self->transfer->data_buffer + *bytes;
  packet[0] = cin;  // High nibble selects the USB-MIDI cable.
  packet[1] = a;
  packet[2] = b;
  packet[3] = c;
  *bytes += 4;
}

static uint8_t scaledVolume(const MidiFade* fade, uint8_t original) {
  return fade->durationUs ? (original * fade->gain + 63) / 127 : original;
}

// Track actual USB order after same-tick controller coalescing.
bool otg_take_smf_visual(otg_smf_visual_t* out) {
  SemaphoreHandle_t lock = __atomic_load_n(&midiLock, __ATOMIC_ACQUIRE);
  if (!lock || xSemaphoreTake(lock, 0) != pdTRUE) return false;
  memset(out->keys, 0, sizeof(out->keys));
  for (int i = 0; i < MIDI_CHANNELS; ++i) {
    SmfVisualChannel* ch = &visualChannels[i];
    for (int j = 0; j < 4; ++j) out->keys[j] |= ch->keys[j];
    out->level[i] = scaledVolume(&midi.fade, ch->peak);
    out->pan[i] = ch->pan;
    out->note[i] = ch->note;
    ch->peak = 0;
  }
  xSemaphoreGive(lock);
  return true;
}

static bool appendMusic(Midi* self, int* bytes, int capacity, uint8_t header,
                        uint8_t a, uint8_t b, uint8_t c) {
  const uint8_t cin = header & 15;
  const uint8_t channel = (header & 0x10) | (a & 15);
  if ((cin == 9 && c) || (cin == 11 && b == 7)) {
    ChannelVolume* v = &self->fade.channels[channel];
    if (!v->used) {
      *v = (ChannelVolume){.original = 100, .sent = 100, .used = true};
      // Set volume before the first note, even when it must wait for the next packet.
      if (cin == 9 && self->fade.durationUs) {
        v->sent = scaledVolume(&self->fade, v->original);
        appendPacket(self, bytes, (header & 0xf0) | 0x0B, 0xB0 | (a & 15), 7, v->sent);
        if (*bytes + 4 > capacity) return false;
      }
    }
    if (cin == 11) {
      v->original = c;
      c = v->sent = scaledVolume(&self->fade, c);
    }
  }
  appendPacket(self, bytes, header, a, b, c);
  return true;
}

static int packFade(Midi* self, int64_t now) {
  MidiFade* fade = &self->fade;
  if (!fade->durationUs || now < fade->nextUs || self->sysexOpen) return 0;
  const int64_t elapsed = now - fade->startUs;
  // Finish the same gain across short transfers before computing the next step.
  if (!fade->updating || elapsed >= fade->durationUs)
    fade->gain = elapsed >= fade->durationUs ? 0 : 127 - elapsed * 127 / fade->durationUs;
  fade->updating = true;
  int bytes = 0;
  for (unsigned ch = 0; ch < OUTPUT_CHANNELS; ++ch) {
    ChannelVolume* v = &fade->channels[ch];
    const uint8_t value = scaledVolume(fade, v->original);
    if (!v->used || v->sent == value) continue;
    if (bytes + 4 > self->packetSize) return bytes;
    appendPacket(self, &bytes, (ch & 0x10) | 0x0B, 0xB0 | (ch & 15), 7, value);
    v->sent = value;
  }
  fade->updating = false;
  fade->nextUs = now + 40000;  // Leave bandwidth for notes over DIN MIDI.
  return bytes;
}

static int packRestore(Midi* self) {
  int bytes = 0;
  for (unsigned ch = 0; ch < OUTPUT_CHANNELS && bytes + 4 <= self->packetSize; ++ch) {
    if (!(self->restoreMask & (1u << ch))) continue;
    appendPacket(self, &bytes, (ch & 0x10) | 0x0B, 0xB0 | (ch & 15), 7, self->restoreVolume[ch]);
    self->restoreMask &= ~(1u << ch);
  }
  return bytes;
}

static bool endsSysEx(const uint8_t* packet) {
  const uint8_t cin = packet[0] & 15;
  return (cin >= 5 && cin <= 7 && packet[cin - 4] == 0xf7) ||
         (cin == 15 && packet[1] == 0xf7);
}

static int64_t dinDeadline(int64_t previous, int64_t now, const uint8_t* data, int bytes) {
  // USB-MIDI CIN determines the payload length, excluding header and padding.
  static const uint8_t lengths[16] = {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};
  // The two DIN outputs drain in parallel.
  int counts[2] = {0};
  for (int i = 0; i < bytes; i += 4) counts[(data[i] >> 4) & 1] += lengths[data[i] & 15];
  const int payload = counts[0] > counts[1] ? counts[0] : counts[1];
  int64_t end = (previous > now ? previous : now) + payload * MIDI_BYTE_US;
  // Drain through F7 and leave a 1 ms gap before starting another transfer.
  if (bytes && endsSysEx(data + bytes - 4)) end += MIDI_LEAD_US + 1000;
  return end;
}

static int packEvents(Midi* self, uint64_t elapsed, bool sysexOnly) {
  int bytes = 0;
  const smf_port_mode_t route = effectivePort(self);
  while (self->next == SMF_EVENT && self->event.timeUs <= elapsed &&
         bytes + 4 <= self->packetSize) {
    const smf_event_t* event = &self->event;
    // Consume both timelines, including tempo and loop markers. Never fold B into A.
    if (event->port > 1 || (route == SMF_PORT_A && event->port != 0) ||
        (route == SMF_PORT_B && event->port != 1)) {
      self->next = smf_next_loop(&self->player, &self->event, &self->loop);
      continue;
    }
    const uint8_t cable = route == SMF_PORT_AUTO ? event->port : 0;
    if (cable) self->sentCableB = true;
    if (!appendMusic(self, &bytes, self->packetSize, (cable << 4) | event->cin,
                     event->bytes[0], event->bytes[1], event->bytes[2])) break;
    // Cable 0 carries A in dual mode, or the selected port in single-output mode.
    if (cable == 0) trackSmfEvent(event);
    if (event->cin == 0x04) {
      self->sysexOpen = true;
      self->sysexCable = cable;
    }
    if (event->cin >= 0x05 && event->cin <= 0x07) self->sysexOpen = false;
    self->next = smf_next_loop(&self->player, &self->event, &self->loop);
    if ((sysexOnly && !self->sysexOpen) ||
        endsSysEx(self->transfer->data_buffer + bytes - 4)) break;
  }
  return bytes;
}

static int packSilence(Midi* self) {
  int bytes = 0;
  if (self->sysexOpen) {
    appendPacket(self, &bytes, (self->sysexCable << 4) | 0x05, 0xF7, 0, 0);
    self->sysexOpen = false;
  }
  while (self->silenceChannel < self->silenceEnd && bytes + 4 <= self->packetSize) {
    // Munt ignores CC120. Release sustain before All Notes Off, even across transfers.
    static const uint8_t controls[] = {120, 64, 123};
    const uint8_t ch = self->silenceChannel;
    appendPacket(self, &bytes, (ch & 0x10) | 0x0B, 0xB0 | (ch & 15), controls[self->silenceStep], 0);
    if (++self->silenceStep == sizeof(controls)) {
      self->silenceStep = 0;
      ++self->silenceChannel;
    }
  }
  return bytes;
}

static int packStream(Midi* self) {
  int bytes = 0;
  while (self->streamHead != self->streamTail && bytes + 4 <= self->packetSize) {
    const uint8_t* event = self->streamPackets[self->streamTail];
    if (!appendMusic(self, &bytes, self->packetSize,
                     event[0], event[1], event[2], event[3])) break;
    if (event[0] == 0x04) {
      self->sysexOpen = true;
      self->sysexCable = 0;
    }
    if (event[0] >= 0x05 && event[0] <= 0x07) self->sysexOpen = false;
    self->streamTail = (self->streamTail + 1) & MIDI_STREAM_MASK;
    if (endsSysEx(event)) break;
  }
  return bytes;
}

// A reset already on the wire must finish even if playback changes mid-transfer.
static bool sendMt32Reset(Midi* self, int64_t now) {
  static const uint8_t reset[4][4] = {
      {0x04, 0xF0, 0x41, 0x10}, {0x04, 0x16, 0x12, 0x7F},
      {0x04, 0x00, 0x00, 0x01}, {0x05, 0xF7, 0, 0},
  };
  int bytes = 0;
  // MT-32 DT1 Display Reset, address 20 01 00, data 00, checksum 5F.
  static const uint8_t display[4][4] = {
      {0x04, 0xF0, 0x41, 0x10}, {0x04, 0x16, 0x12, 0x20},
      {0x04, 0x01, 0x00, 0x00}, {0x06, 0x5F, 0xF7, 0},
  };
  const uint8_t (*packets)[4] = self->sendingDisplayReset ? display : reset;
  while (self->mt32ResetPacket < 4 && bytes + 4 <= self->packetSize) {
    const uint8_t* packet = packets[self->mt32ResetPacket++];
    appendPacket(self, &bytes, packet[0], packet[1], packet[2], packet[3]);
  }
  return submitTransfer(self, bytes, now);
}

// ZMD can split a GS Reset across several $EC commands. Match the packets
// after transmission, independent of command and USB transfer boundaries.
static bool streamSentGsReset(Midi* self, const uint8_t* data, int bytes) {
  static const uint8_t reset[][4] = {
      {4, 0xf0, 0x41, 0}, {4, 0x42, 0x12, 0x40},
      {4, 0, 0x7f, 0}, {6, 0x41, 0xf7, 0},
  };
  for (int i = 0; i < bytes; i += 4) {
    const uint8_t* packet = data + i;
    if (packet[0] == 15 && packet[1] >= 0xf8) continue;
    if (memcmp(packet, reset[0], 3) == 0) {
      self->gsResetPart = 1;  // Device ID varies.
    } else if (self->gsResetPart && memcmp(packet, reset[self->gsResetPart], 4) == 0) {
      if (++self->gsResetPart == 4) {
        self->gsResetPart = 0;
        return true;  // packStream ends the transfer at F7.
      }
    } else {
      self->gsResetPart = 0;
    }
  }
  return false;
}

static bool serviceMidi(Midi* self, int64_t now) {
  if (self->pending) return now - self->lastSubmit < 1000000;
  if (self->submitted) {
    self->submitted = false;
    if (self->transfer->status != USB_TRANSFER_STATUS_COMPLETED ||
        self->transfer->actual_num_bytes != self->transfer->num_bytes)
      return false;
    self->dinReadyAt = dinDeadline(self->dinReadyAt, now, self->transfer->data_buffer,
                                   self->transfer->actual_num_bytes);
    if (self->streamActive && streamSentGsReset(self, self->transfer->data_buffer,
                                                self->transfer->actual_num_bytes))
      self->dinReadyAt += 100000;  // Allow the module to reset before pitch bend range and other CCs.
    else if (self->streamActive && self->streamSetup && self->transfer->actual_num_bytes >= 4 &&
             endsSysEx(self->transfer->data_buffer + self->transfer->actual_num_bytes - 4)) {
      // Z-MUSIC common commands wait three VBlanks after F7 (eox_w).
      // dinDeadline already includes 1 ms. Keep the longer GS reset wait above.
      self->dinReadyAt += 49000;
    }
  }

  if (self->mt32ResetPacket == 4) {
    self->mt32ResetPacket = 0;
    // Wait for the module before the next SysEx or the first song event.
    self->mt32ReadyAt = now + (self->sendingDisplayReset ? 40000 : 100000);
    if (!self->sendingDisplayReset) self->displayResetRequested = true;
    self->sendingDisplayReset = false;
  }
  if (now + MIDI_LEAD_US < self->dinReadyAt) return true;
  if (self->mt32ResetPacket) return sendMt32Reset(self, now);
  if (now < self->mt32ReadyAt) return true;

  if (self->finishSysex && self->sysexOpen && self->next == SMF_EVENT) {
    // Finish an already-started SysEx before sending channel controls on pause.
    const int bytes = packEvents(self, self->event.timeUs, true);
    return submitTransfer(self, bytes, now);
  }
  self->finishSysex = false;

  if (self->silenceChannel < self->silenceEnd) {
    return submitTransfer(self, packSilence(self), now);
  }

  if (self->restoreMask) return submitTransfer(self, packRestore(self), now);
  // Recheck queued requests after a song change. An in-flight SysEx finishes above.
  if (self->displayResetRequested || self->mt32ResetRequested) {
    const bool laOnly = self->streamActive ? self->streamLaOnly
        : self->file.data && midi_is_la_only(self->file.midiDevices);
    if (!laOnly) {
      self->displayResetRequested = false;
      self->mt32ResetRequested = false;
    }
  }
  if (self->displayResetRequested &&
      !(self->mt32ResetRequested && self->status.playback == OTG_PLAYBACK_PLAYING)) {
    self->displayResetRequested = false;
    self->sendingDisplayReset = true;
    return sendMt32Reset(self, now);
  }
  if (self->streamActive) {
    const int fadeBytes = packFade(self, now);
    if (fadeBytes) return submitTransfer(self, fadeBytes, now);
  }
  if (self->streamActive && self->streamHead != self->streamTail) {
    self->sentMidi = true;
    return submitTransfer(self, packStream(self), now);
  }

  if (self->status.playback != OTG_PLAYBACK_PLAYING) return true;
  if (self->next == SMF_INVALID) {
    self->cachePath[0] = '\0';
    self->status.positionUs = 0;
    self->status.playback = OTG_PLAYBACK_ERROR;
    endPass(self);
    return true;
  }

  if (self->mt32ResetRequested) {
    self->mt32ResetRequested = false;
    return sendMt32Reset(self, now);
  }
  if (self->startedAt < 0) self->startedAt = now - (int64_t)self->status.positionUs;
  self->status.positionUs = now - self->startedAt;
  // Use song time so pausing also freezes the fade.
  if (self->fade.durationUs) {
    const int64_t position = self->status.positionUs;
    const bool finished = position - self->fade.startUs >= self->fade.durationUs;
    if (finished) self->fade.nextUs = 0;
    const int fadeBytes = packFade(self, position);
    if (fadeBytes) return submitTransfer(self, fadeBytes, now);
    if (finished && !self->sysexOpen) {
      endPass(self);
      self->status.playback = OTG_PLAYBACK_DONE;
      return true;
    }
  }
  const int bytes = packEvents(self, self->status.positionUs, false);
  if (bytes > 0) {
    self->sentMidi = true;
    return submitTransfer(self, bytes, now);
  }
  if (self->next == SMF_END && self->event.timeUs <= self->status.positionUs) {
    const uint64_t boundary = self->event.timeUs;
    const bool canLoop = self->loop.valid && self->player.tick > self->loop.start.tick &&
                         boundary > self->loop.start.timeUs;
    // The first loopEnd completes one pass, even when the song has an intro.
    const bool limit = canLoop && !self->fade.durationUs && self->loopLimit &&
                       ++self->passes >= self->loopLimit;
    if (!canLoop || (limit && !self->fadeMs)) {
      self->status.positionUs = boundary;
      endPass(self);
      self->status.playback = OTG_PLAYBACK_DONE;
      return true;
    }
    if (limit) {
      self->fade.startUs = boundary;
      self->fade.durationUs = self->fadeMs * 1000u;
      self->fade.gain = 127;
    }
    // Restore track cursors, running status and tempo without resetting the synth or clock.
    self->player = self->loop.start;
    self->player.timeUs = boundary;
    self->next = smf_next_loop(&self->player, &self->event, &self->loop);
  }
  return true;
}

static bool recoverMidiOutput(Midi* self, usb_host_client_handle_t client,
                              const DeviceEvents* events) {
  usb_transfer_t* transfer = self->transfer;
  usb_host_endpoint_halt(transfer->device_handle, transfer->bEndpointAddress);
  if (usb_host_endpoint_flush(transfer->device_handle, transfer->bEndpointAddress) != ESP_OK) {
    return false;
  }
  do {
    pumpHost(client, self->pending ? pdMS_TO_TICKS(20) : 0);
  } while (self->pending);
  if (events->detached ||
      usb_host_endpoint_clear(transfer->device_handle, transfer->bEndpointAddress) != ESP_OK) {
    return false;
  }

  SemaphoreHandle_t lock = lockMidi();
  self->submitted = false;
  self->finishSysex = false;
  self->mt32ResetPacket = 0;
  self->mt32ReadyAt = 0;
  self->dinReadyAt = 0;
  self->silenceChannel = self->silenceEnd = 0;
  self->sentMidi = true;  // Stop leftover notes when playback is requested again.
  setOutputReady(self, true);
  self->status.error = ESP_OK;
  self->status.playback = OTG_PLAYBACK_ERROR;
  xSemaphoreGive(lock);
  return true;
}

static void releaseMidiInterface(usb_host_client_handle_t client, usb_device_handle_t device,
                                 uint8_t interfaceNumber) {
  // The host can still be finishing endpoint callbacks after a disconnect.
  while (usb_host_interface_release(client, device, interfaceNumber) == ESP_ERR_INVALID_STATE) {
    pumpHost(client, pdMS_TO_TICKS(20));
  }
}

static void useMidiOutput(Midi* self, usb_host_client_handle_t client, usb_device_handle_t device,
                          const DeviceEvents* events, const MidiOutput* port,
                          otg_status_t connected) {
  connected.error = usb_host_interface_claim(client, device, port->interfaceNumber, 0);
  if (connected.error != ESP_OK) {
    publishStatus(connected);
    return;
  }

  connected.error = initTransfer(self, device, port);
  if (connected.error != ESP_OK) {
    releaseMidiInterface(client, device, port->interfaceNumber);
    publishStatus(connected);
    return;
  }

  SemaphoreHandle_t lock = lockMidi();
  self->dualCable = port->dualCable;
  self->outputClient = client;
  setOutputReady(self, true);
  self->status = connected;
  rewindMidi(self);
  xSemaphoreGive(lock);

  while (!events->detached) {
    lock = lockMidi();
    const bool ok = serviceMidi(self, esp_timer_get_time());
    const bool active = self->streamActive || self->pending || self->mt32ResetPacket ||
                        self->restoreMask || self->silenceChannel < self->silenceEnd ||
                        self->status.playback == OTG_PLAYBACK_PLAYING;
    if (!ok) {
      setOutputReady(self, false);
      clearMidiStream(self);
      self->status.error = ESP_FAIL;
      rewindMidi(self);
      self->status.playback = OTG_PLAYBACK_ERROR;
    }
    xSemaphoreGive(lock);
    if (!ok) {
      if (!recoverMidiOutput(self, client, events)) break;
      continue;
    }

    if (active) {
      uint32_t eventFlags = 0;
      usb_host_lib_handle_events(0, &eventFlags);
      // Resume as soon as the transfer completes or the playback task queues MIDI.
      usb_host_client_handle_events(client, 1);
    } else {
      pumpHost(client, pdMS_TO_TICKS(20));
    }
  }

  // Drain the cancellation callback before freeing the transfer and USB interface.
  while (self->pending) {
    cancelTransfer(self);
    pumpHost(client, pdMS_TO_TICKS(20));
  }
  usb_host_transfer_free(self->transfer);
  releaseMidiInterface(client, device, port->interfaceNumber);
  lock = lockMidi();
  setOutputReady(self, false);
  resetSmfVisual();
  clearMidiStream(self);
  self->fade = (MidiFade){0};
  self->passes = 0;
  self->restoreMask = 0;
  self->dualCable = false;
  self->sentCableB = false;
  self->outputClient = NULL;
  self->transfer = NULL;
  self->submitted = false;
  self->sentMidi = false;
  self->sysexOpen = false;
  self->finishSysex = false;
  self->mt32ResetPacket = 0;
  self->mt32ReadyAt = 0;
  self->dinReadyAt = 0;
  self->silenceChannel = self->silenceEnd = 0;
  xSemaphoreGive(lock);
}

static usb_device_handle_t openPresentDevice(usb_host_client_handle_t client) {
  uint8_t addresses[127];  // USB addresses are 1 through 127.
  int count = 0;
  if (usb_host_device_addr_list_fill(sizeof(addresses), addresses, &count) != ESP_OK) return NULL;
  for (int i = 0; i < count; ++i) {
    usb_device_handle_t device = NULL;
    if (usb_host_device_open(client, addresses[i], &device) == ESP_OK) return device;
  }
  return NULL;
}

static esp_err_t runHost(void) {
  usb_host_config_t hostConfig = {0};
  hostConfig.skip_phy_setup = false;
  esp_err_t result = usb_host_install(&hostConfig);
  if (result != ESP_OK) return result;

  DeviceEvents events = {0};
  usb_host_client_config_t clientConfig = {0};
  clientConfig.max_num_event_msg = 4;
  clientConfig.async.client_event_callback = onDeviceEvent;
  clientConfig.async.callback_arg = &events;
  usb_host_client_handle_t client = NULL;
  result = usb_host_client_register(&clientConfig, &client);
  if (result != ESP_OK) {
    usb_host_uninstall();
    return result;
  }

  publishStatus((otg_status_t){.state = OTG_STATE_WAITING});
  int64_t nextScan = 0;
  while (true) {
    pumpHost(client, pdMS_TO_TICKS(20));

    if (events.detached) {
      if (usb_host_device_close(client, events.device) == ESP_OK) {
        events.device = NULL;
        events.detached = false;
        events.scanRequested = true;
      }
      // Give the host another event pass to finish freeing the previous device.
      continue;
    }

    if (events.device != NULL) continue;
    const int64_t now = esp_timer_get_time();
    if (!events.scanRequested && now < nextScan) continue;
    events.scanRequested = false;
    nextScan = now + 100000;

    // Retry transient open failures and find devices even without another NEW_DEV.
    const usb_device_handle_t device = openPresentDevice(client);
    if (device == NULL) continue;
    events.device = device;

    const usb_device_desc_t* descriptor = NULL;
    otg_status_t connected = {.state = OTG_STATE_CONNECTED};
    connected.error = usb_host_get_device_descriptor(device, &descriptor);
    MidiOutput output = {0};
    if (connected.error == ESP_OK) {
      connected.vendorId = descriptor->idVendor;
      connected.productId = descriptor->idProduct;
      connected.error = identifyMidiPorts(device, &connected, &output);
    }
    if (connected.error == ESP_OK && output.endpoint != 0) {
      useMidiOutput(&midi, client, device, &events, &output, connected);
    } else {
      publishStatus(connected);
    }
  }
}

static void hostTask(void* arg) {
  (void)arg;
  publishStatus((otg_status_t){.state = OTG_STATE_ERROR, .error = runHost()});
  vTaskDelete(NULL);
}

void otg_start(uint8_t* cache, size_t capacity) {
  if (__atomic_load_n(&midiLock, __ATOMIC_ACQUIRE) != NULL) return;
  midi.cache = cache;
  midi.cacheCapacity = capacity < MIDI_CACHE_SIZE ? capacity : MIDI_CACHE_SIZE;
  __atomic_store_n(&midiLock, xSemaphoreCreateMutexStatic(&midiLockStorage), __ATOMIC_RELEASE);
  // usb_host_install runs in hostTask. Keep USB interrupts off the OKIM6258 MCK core.
  if (xTaskCreatePinnedToCore(hostTask, "midiUsbHost", 4096, NULL, 2, NULL, PRO_CPU_NUM) !=
      pdPASS) {
    publishStatus((otg_status_t){.state = OTG_STATE_ERROR, .error = ESP_ERR_NO_MEM});
  }
}

static esp_err_t readMidiFile(const char* path, MidiFile* source) {
  FILE* file = fopen(path, "rb");
  if (file == NULL) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;

  esp_err_t result = ESP_FAIL;
  if (fseek(file, 0, SEEK_END) == 0) {
    const long size = ftell(file);
    if (size >= 0 && (size_t)size > midi.cacheCapacity) {
      result = ESP_ERR_INVALID_SIZE;
    } else if (size >= 0 && size < 14) {
      result = ESP_ERR_INVALID_RESPONSE;
    } else if (size >= 14 && fseek(file, 0, SEEK_SET) == 0) {
      // Stop any parser using the cache before overwriting it. USB sends from its own buffer.
      SemaphoreHandle_t lock = lockMidi();
      if (midi.file.data == midi.cache) discardMidiFile(&midi);
      xSemaphoreGive(lock);

      if (fread(midi.cache, 1, (size_t)size, file) == (size_t)size) {
        source->data = midi.cache;
        source->size = (size_t)size;
        result = ESP_OK;
        if (memcmp(midi.cache, "MThd", 4) != 0) {
          result = qtma_to_smf(midi.cache, &source->size, midi.cacheCapacity, &source->quickTime);
        }
        if (result == ESP_OK) result = openMidi(source);
      }
    }
  }
  fclose(file);
  return result;
}

static esp_err_t loadMidiFile(const char* path, bool fromSd, bool play, uint32_t number,
                              uint32_t count) {
  if (path == NULL || *path == '\0' || (fromSd && (path[0] != '/' || path[1] == '\0'))) {
    return ESP_ERR_INVALID_ARG;
  }

  MidiFile source = {0};
  const char* name = strrchr(path, '/');
  name = name == NULL ? path : name + 1;
  otg_decode_title((const uint8_t*)name, strlen(name), source.title, sizeof(source.title));

  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return ESP_ERR_INVALID_STATE;
  if (midi.loading) {
    xSemaphoreGive(lock);
    return ESP_ERR_INVALID_STATE;
  }
  midi.loading = true;
  xSemaphoreGive(lock);

  esp_err_t result = ESP_OK;
  const char* vfsPath = path;
  char sdPath[MIDI_PATH_CAPACITY];
  if (fromSd) {
    const char* mountPath = otg_mount_sd();
    if (mountPath == NULL) {
      result = ESP_ERR_NOT_FOUND;
    } else {
      const int length = snprintf(sdPath, sizeof(sdPath), "%s%s", mountPath, path);
      if (length < 0 || length >= (int)sizeof(sdPath)) result = ESP_ERR_INVALID_SIZE;
      vfsPath = sdPath;
    }
  } else if (strlen(path) >= MIDI_PATH_CAPACITY) {
    result = ESP_ERR_INVALID_SIZE;
  }

  xSemaphoreTake(lock, portMAX_DELAY);
  if (result == ESP_OK && midi.cache == NULL) result = ESP_ERR_NO_MEM;
  if (result == ESP_OK) {
    if (play && strcmp(vfsPath, midi.cachePath) == 0) {
      source = midi.file;
    } else {
      xSemaphoreGive(lock);
      result = readMidiFile(vfsPath, &source);
      xSemaphoreTake(lock, portMAX_DELAY);
    }
  }

  midi.fileError = result;
  if (result == ESP_OK) {
    strcpy(midi.cachePath, vfsPath);
    if (play) playMidi(&midi);
  }
  memcpy(midi.title, source.title, sizeof(midi.title));
  midi.trackNumber = number;
  midi.trackCount = count;
  midi.quickTime = source.quickTime;
  midi.loading = false;
  xSemaphoreGive(lock);
  return result;
}

esp_err_t otg_open_file(const char* path) {
  return loadMidiFile(path, false, false, 0, 0);
}

esp_err_t otg_open_sd_track(const char* path, uint32_t number, uint32_t count) {
  return loadMidiFile(path, true, false, number, count);
}

esp_err_t otg_play_sd_file(const char* path) {
  return otg_play_sd_track(path, 0, 0);
}

esp_err_t otg_play_sd_track(const char* path, uint32_t number, uint32_t count) {
  return loadMidiFile(path, true, true, number, count);
}

void otg_play(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  playMidi(&midi);
  xSemaphoreGive(lock);
}

void otg_pause(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  pauseMidi(&midi);
  xSemaphoreGive(lock);
}

void otg_reset(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  resetMidiOutput(&midi);
  rewindMidi(&midi);
  xSemaphoreGive(lock);
}

// Applied when opening an SMF, never switch a live note to another cable.
void otg_set_smf_port(smf_port_mode_t mode) {
  SemaphoreHandle_t lock = lockMidi();
  if (!lock) return;
  midi.nextPortMode = mode;
  xSemaphoreGive(lock);
}

void otg_set_smf_loops(uint16_t count, uint16_t fadeMs) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  midi.loopLimit = count;
  midi.fadeMs = fadeMs;
  xSemaphoreGive(lock);
}

void otg_fade_midi_stream(uint16_t durationMs) {
  if (!durationMs) return;
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  if (midi.streamActive && !midi.fade.durationUs) {
    midi.fade.startUs = esp_timer_get_time();
    midi.fade.durationUs = durationMs * 1000u;
    midi.fade.gain = 127;
  }
  xSemaphoreGive(lock);
}

bool otg_begin_midi_stream(uint32_t connection, bool laOnly) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return false;
  bool ready = midi.outputReady && connection == otg_midi_connection() && midi.file.data == NULL;
  if (ready && midi.streamPackets == NULL) {
    midi.streamPackets = heap_caps_malloc(MIDI_STREAM_PACKETS * sizeof(*midi.streamPackets),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ready = midi.streamPackets != NULL;
  }
  if (ready) {
    midi.streamLaOnly = laOnly;
    if (!midi.streamActive) midi.displayResetRequested = laOnly;
    midi.streamSetup = true;
    midi.streamActive = true;
    usb_host_lib_unblock();
  }
  xSemaphoreGive(lock);
  return ready;
}

void otg_set_midi_tick(bool active) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  if (midi.streamActive) {
    if (active) midi.streamSetup = false;
    midi.streamTick = active;
    if (!active && midi.streamHead != midi.streamWrite) {
      const bool queueWasEmpty = midi.streamHead == midi.streamTail;
      midi.streamHead = midi.streamWrite;
      if (queueWasEmpty && !midi.submitted) usb_host_client_unblock(midi.outputClient);
    }
  }
  xSemaphoreGive(lock);
}

static bool deferMidiControl(uint8_t control) {
  switch (control) {
    case 1:   // Modulation
    case 7:   // Channel volume
    case 10:  // Pan
    case 11:  // Expression
    case 91:  // Reverb send
    case 93:  // Chorus send
      return true;
    default:
      return false;
  }
}

// The caller reserves room for a SysEx terminator and the packet that follows it.
static void queueMidiPacket(Midi* self, uint8_t cin, const uint8_t* data, unsigned count) {
  unsigned slot = self->streamWrite;
  if (self->streamTick && cin == 0x09 && data[2] != 0) {
    // Stop after the last control for this channel. Keep the controls in their original order.
    const uint8_t controlStatus = 0xb0 | (data[0] & 0x0f);
    while (slot != self->streamHead) {
      const unsigned prev = (slot - 1) & MIDI_STREAM_MASK;
      if (self->streamPackets[prev][1] == controlStatus) break;
      memcpy(self->streamPackets[slot], self->streamPackets[prev], 4);
      slot = prev;
    }
  }
  uint8_t* packet = self->streamPackets[slot];
  packet[0] = cin;
  memset(packet + 1, 0, 3);
  memcpy(packet + 1, data, count);
  self->streamWrite = (self->streamWrite + 1) & MIDI_STREAM_MASK;
  if (!(self->streamTick && cin == 0x0b && deferMidiControl(data[1]))) {
    self->streamHead = (slot + 1) & MIDI_STREAM_MASK;
  }
}

static void endStreamSysEx(Midi* self) {
  MidiByteStream* stream = &self->stream;
  stream->bytes[stream->count++] = 0xf7;
  queueMidiPacket(self, 4 + stream->count, stream->bytes, stream->count);
  *stream = (MidiByteStream){0};
}

static void streamMidiByte(Midi* self, uint8_t byte) {
  MidiByteStream* stream = &self->stream;
  if (byte >= 0xf8) {
    queueMidiPacket(self, 0x0f, &byte, 1);
    return;
  }
  if (stream->sysex) {
    if (!(byte & 0x80)) {
      stream->bytes[stream->count++] = byte;
      if (stream->count == 3) {
        queueMidiPacket(self, 0x04, stream->bytes, 3);
        stream->count = 0;
      }
      return;
    }
    endStreamSysEx(self);
    if (byte == 0xf7) return;
  }
  if (byte & 0x80) {
    *stream = (MidiByteStream){.bytes = {byte}, .count = 1, .status = byte, .sysex = byte == 0xf0};
    if (byte >= 0xf4) {
      if (byte >= 0xf6) queueMidiPacket(self, 0x05, &byte, 1);
      *stream = (MidiByteStream){0};
    }
    return;
  }
  if (!stream->status) return;

  const uint8_t type = stream->status >> 4;
  const bool oneDataByte =
      type == 0x0c || type == 0x0d || stream->status == 0xf1 || stream->status == 0xf3;
  const unsigned count = oneDataByte ? 2 : 3;
  stream->bytes[stream->count++] = byte;
  if (stream->count == count) {
    queueMidiPacket(self, type == 0x0f ? count : type, stream->bytes, count);
    if (type == 0x0f)
      *stream = (MidiByteStream){0};
    else
      stream->count = 1;  // Running status keeps bytes[0].
  }
}

bool otg_send_midi_bytes(const uint8_t* data, size_t size) {
  int64_t lastProgress = esp_timer_get_time();
  while (size) {
    SemaphoreHandle_t lock = lockMidi();
    if (lock == NULL) return false;
    if (!midi.streamActive) {
      xSemaphoreGive(lock);
      return false;
    }
    const size_t before = size;
    // Setup dumps can fill the queue while the USB-DIN interface drains a bulk transfer.
    const int64_t timeoutUs = midi.streamTick ? 50000 : 1200000;
    if (midi.dinReadyAt > lastProgress) lastProgress = midi.dinReadyAt;
    const bool queueWasEmpty = midi.streamHead == midi.streamTail;
    while (size && ((midi.streamTail - midi.streamWrite - 1) & MIDI_STREAM_MASK) >= 2) {
      streamMidiByte(&midi, *data++);
      --size;
    }
    // Release held controls if the queue fills before the tick has finished.
    if (size) midi.streamHead = midi.streamWrite;
    if (queueWasEmpty && midi.streamHead != midi.streamTail && !midi.submitted)
      usb_host_client_unblock(midi.outputClient);
    xSemaphoreGive(lock);
    if (!size) return true;
    const int64_t now = esp_timer_get_time();
    if (before != size && now > lastProgress) lastProgress = now;
    if (now - lastProgress >= timeoutUs) return false;
    vTaskDelay(1);
  }
  return true;
}

bool otg_midi_stream_pending(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return false;
  const bool pending = midi.streamActive && (midi.displayResetRequested || midi.mt32ResetPacket ||
                                             esp_timer_get_time() < midi.mt32ReadyAt ||
                                             esp_timer_get_time() < midi.dinReadyAt ||
                                             midi.submitted || midi.streamHead != midi.streamTail ||
                                             midi.restoreMask || midi.silenceChannel < midi.silenceEnd);
  xSemaphoreGive(lock);
  return pending;
}

void otg_close_file(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  discardMidiFile(&midi);
  midi.title[0] = '\0';
  midi.trackNumber = 0;
  midi.trackCount = 0;
  midi.quickTime = false;
  midi.fileError = ESP_OK;
  xSemaphoreGive(lock);
}

void otg_request_playback(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return;
  if (midi.status.playback == OTG_PLAYBACK_PLAYING) {
    pauseMidi(&midi);
  } else {
    playMidi(&midi);
  }
  xSemaphoreGive(lock);
}

otg_status_t otg_get_status(void) {
  SemaphoreHandle_t lock = lockMidi();
  if (lock == NULL) return (otg_status_t){.state = OTG_STATE_STARTING};
  otg_status_t snapshot = midi.status;
  snapshot.fileError = midi.fileError;
  snapshot.midiDevices = midi.file.midiDevices;
  snapshot.outputReady = midi.outputReady;
  snapshot.smfPort = effectivePort(&midi);
  memcpy(snapshot.title, midi.title, sizeof(snapshot.title));
  snapshot.trackNumber = midi.trackNumber;
  snapshot.trackCount = midi.trackCount;
  snapshot.quickTime = midi.quickTime;
  snapshot.usesBothPorts = midi.file.usesBothPorts;
  xSemaphoreGive(lock);
  return snapshot;
}
