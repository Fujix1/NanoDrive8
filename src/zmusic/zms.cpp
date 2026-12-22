#include "zmusic.h"

#include <initializer_list>
#include <string.h>

// Z-MUSIC SYSTEM v2.08 MML compiler. Copyright (C) 1991-1994 Zenji Nishikawa.
// Reference: reference/zmusic2/unified/mml_compile.s.
namespace {
constexpr int kTrackCount = 80;
constexpr int kWholeNoteTicks = 192;
constexpr int kMissing = INT32_MIN;
constexpr int kAdpcmChannel = 8;
constexpr int kPcm8FirstChannel = 0x8008;
constexpr int kPcm8SecondChannel = 25;
constexpr int kPcm8LastChannel = 31;
constexpr int kSemitones[] = {9, 11, 0, 2, 4, 5, 7};

int upper(int c) { return c >= 'a' && c <= 'z' ? c - ('a' - 'A') : c; }
bool digit(int c) { return c >= '0' && c <= '9'; }
bool inRange(int n, int lo, int hi) { return n >= lo && n <= hi; }
bool isAdpcm(int channel) {
  return channel == kAdpcmChannel || channel == kPcm8FirstChannel ||
         inRange(channel, kPcm8SecondChannel, kPcm8LastChannel);
}
bool isMidi(int channel) { return inRange(channel, 9, 24); }
int channelNumber(int number, bool midiBase) {
  if (midiBase && number <= 25) return number <= 16 ? number + 8 : number - 17;
  return number - 1;
}
int pcm8Channel(int number) {
  return number == 1 ? kPcm8FirstChannel : kPcm8SecondChannel + number - 2;
}

struct Input {
  const uint8_t* p;
  const uint8_t* end;

  int peek() const { return p != end ? *p : 0; }
  bool consume(int c) {
    if (p == end || upper(*p) != c) return false;
    ++p;
    return true;
  }
  bool word(const char* s) {
    Input next = *this;
    while (*s) {
      if (!next.consume(*s++)) return false;
    }
    *this = next;
    return true;
  }
  void line() {
    while (p != end && *p != '\n' && *p != '\r' && *p != 0x1a && *p != 0) ++p;
  }
  void spaces(bool sameLine = false) {
    while (p != end) {
      if (sameLine && (*p == '\r' || *p == '\n' || *p == '/')) break;
      if (*p == '/') {
        line();
      } else if (*p == 0x81 && end - p >= 2 && p[1] == 0x40) {
        p += 2;  // Shift_JIS の全角スペース
      } else if (*p <= ' ' && *p != 0 && *p != 0x1a) {
        ++p;
      } else {
        break;
      }
    }
  }
  void separators() {
    spaces();
    while (consume(',')) spaces();
  }
  bool done() const { return p == end || peek() == 0 || peek() == 0x1a; }
  bool bracketWord(const char* s) {
    Input next = *this;
    for (; *s; ++s) {
      next.spaces(true);
      if (!next.consume(*s)) return false;
    }
    *this = next;
    return true;
  }
  bool integer(uint32_t& value, bool& negative, uint32_t limit, bool sameLine, bool allowSignOnly = false) {
    spaces(sameLine);
    Input next = *this;
    negative = next.consume('-');
    // get_num は負号の後でも skip_plus2、skip_spc2 の順で読み進める。
    const bool hasSign = negative || next.peek() == '+';
    while (next.peek() == '+') ++next.p;
    next.spaces(true);
    const int radix = next.consume('$') ? 16 : next.consume('%') ? 2 : 10;
    value = 0;
    bool found = false;
    while (!next.done()) {
      const int c = upper(next.peek());
      const int n = digit(c) ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
      if (n >= radix) break;
      if (value > (limit - n) / radix) return false;
      value = value * radix + n;
      ++next.p;
      found = true;
    }
    // ZMSC.HAS の wrt_send_data は get_num が符号だけを読んだ場合も値 0 を出力する。
    if (!found && !(allowSignOnly && hasSign && radix == 10)) return false;
    *this = next;
    return true;
  }

  int number(bool sameLine = false, uint32_t limit = UINT16_MAX) {
    uint32_t value;
    bool negative;
    if (!integer(value, negative, limit, sameLine)) return kMissing;
    return negative ? -static_cast<int>(value) : static_cast<int>(value);
  }
};

struct Output {
  uint8_t* data;
  size_t capacity;
  size_t pos = 0;
  bool full = false;

  Output(uint8_t* dest, size_t limit) : data(dest), capacity(limit) {}
  void put(unsigned value) {
    if (pos == capacity) {
      full = true;
    } else {
      if (data) data[pos] = value;
      ++pos;
    }
  }
  void bytes(std::initializer_list<unsigned> values) {
    for (unsigned value : values) put(value);
  }
  void word(size_t value) { bytes({static_cast<unsigned>(value >> 8), static_cast<unsigned>(value)}); }
  void patchWord(size_t at, size_t value) {
    if (!full && data) {
      data[at] = static_cast<uint8_t>(value >> 8);
      data[at + 1] = static_cast<uint8_t>(value);
    }
  }
};

bool writeMidiBytes(Output& out, Input& in, unsigned directMax, bool sameLine,
                    unsigned& checksum, bool allowSignOnly = false) {
  for (;;) {
    while (in.consume(',')) in.spaces(sameLine);
    uint32_t value;
    bool negative;
    if (!in.integer(value, negative, UINT32_MAX, sameLine, allowSignOnly)) {
      if (digit(in.peek()) || in.peek() == '$' || in.peek() == '%') return false;
      break;
    }
    if (negative && !(allowSignOnly && value == 0)) return false;
    if (value <= directMax) {
      out.put(value);
      checksum += value;
    } else {
      for (uint32_t rest = value; rest; rest >>= 7) {
        out.put(rest & 127);
        checksum += rest & 127;
      }
    }
    in.spaces(sameLine);
  }
  return !out.full;
}

struct Repeat {
  size_t start, exitOffset;
  bool finalEnding;
  unsigned count, endingsLeft;
};

struct NoteModifiers {
  int gate = 0;
  int velocity = kMissing;
  unsigned velocityCommand = 0xd9;
};

struct Track {
  Output* out;
  int whole;
  bool adpcm;
  bool midi;
  const uint8_t* trackNumbers;
  int octave = 4;
  int length = 48;
  int quantize = 8;
  bool fixedGate = false;
  int keySignature[7] = {};
  int transpose = 0;
  int portamentoDelay = 0;
  int bendDelay = 0;
  int chordDelay = 0;
  int fmMasterVolume = 255;
  int velocityLevel = 127;
  int relativeVolume = 1;
  int relativeVelocity = 1;
  bool midiChannelBase = false;
  bool relativeVolumeIsVelocity = false;
  bool debugMarkers = false;
  uint8_t velocities[16] = {};
  unsigned velocityCount = 0, velocityIndex = 0;
  bool velocityEnabled = false;
  bool temporaryVelocity = false;
  size_t lastGate = 0;
  bool wideGate = false;
  unsigned repeatDepth = 0;
  Repeat repeats[8] = {};
  int tupletNotes = 0;
  int tupletTicks = 0;
  int tupletRemainder = 0;
  bool inTuplet = false;

  Track(Output& dest, int wholeTicks, int channel, const uint8_t* numbers)
      : out(&dest), whole(wholeTicks), adpcm(isAdpcm(channel)), midi(isMidi(channel)), trackNumbers(numbers),
        length(wholeTicks / 4) {}

  int duration(Input& in, int defaultTicks, bool* tieBeforeExtension = nullptr) {
    in.spaces(true);
    const bool absolute = in.consume('*');
    const int value = in.number(true);
    if (value == kMissing && (absolute || digit(in.peek()) || in.peek() == '$')) return kMissing;
    if (value != kMissing && !inRange(value, absolute ? 0 : 1, absolute ? 65534 : whole))
      return kMissing;
    const int ticks = value == kMissing ? defaultTicks : absolute ? value : whole / value;
    return durationSuffix(in, ticks, defaultTicks, tieBeforeExtension);
  }

  int durationSuffix(Input& in, int ticks, int defaultTicks, bool* tieBeforeExtension = nullptr) {
    int fraction = ticks;
    // 原版と同じく改行前までを音長として扱う。
    in.spaces(true);
    for (;;) {
      // 音符の &^ は延長後にタイを付ける。通常の & は token で処理する。
      if (tieBeforeExtension && in.peek() == '&') {
        Input next = in;
        ++next.p;
        next.spaces(true);
        if (next.peek() != '^') break;
        *tieBeforeExtension = true;
        in = next;
      }
      if (in.consume('.')) {
        fraction /= 2;
      } else if (in.consume('^')) {
        in.spaces(true);
        const bool direct = in.consume('*');
        const int extra = in.number(true);
        if (extra == kMissing && !direct) fraction = defaultTicks;
        else if (inRange(extra, 1, direct ? 65534 : whole))
          fraction = direct ? extra : whole / extra;
        else
          return kMissing;
      } else {
        break;
      }
      ticks += fraction;
      if (ticks > 65534) return kMissing;
      in.spaces(true);
    }
    return ticks <= 65534 ? ticks : kMissing;
  }

  int pitch(Input& in, int letter) const {
    in.spaces(true);
    int accidental = in.consume('!') ? 0 : keySignature[letter - 'A'];
    for (;;) {
      in.spaces(true);
      if (in.consume('+') || in.consume('#')) ++accidental;
      else if (in.consume('-')) --accidental;
      else break;
    }
    return (octave + 1) * 12 + kSemitones[letter - 'A'] + accidental + transpose;
  }

  int defaultGate(int step) const {
    if (quantize < 0) {
      const int ticks = -quantize;
      if (ticks >= step) return step;
      return fixedGate ? ticks : step - ticks;
    }
    const int value = step * quantize / 8;
    return value > 0 ? value : 1;
  }

  int gate(Input& in, int step) {
    return in.consume(',') ? duration(in, 0) : defaultGate(step);
  }

  bool readNoteModifiers(Input& in, NoteModifiers& modifiers) {
    in.spaces();
    if (!in.consume(',')) return true;
    in.spaces();
    const int next = in.peek();
    if (digit(next) || next == '*' || next == '$' || next == '%') {
      modifiers.gate = duration(in, 0);
      if (modifiers.gate <= 0) return false;
    }
    if (!in.consume(',')) return true;
    in.spaces();
    const int sign = in.peek();
    const int value = in.number();
    if (!inRange(value, -127, 127)) return false;
    modifiers.velocity = value < 0 ? -value : value;
    modifiers.velocityCommand = sign == '+' ? 0xdau : sign == '-' ? 0xdbu : 0xd9u;
    return true;
  }

  bool velocitySequence(Input& in) {
    if (adpcm) return false;
    in.spaces();
    if (in.peek() != ',' && in.peek() != '+' && in.peek() != '-' &&
        in.peek() != '$' && in.peek() != '%' && !digit(in.peek())) {
      velocityEnabled = false;
      return true;
    }
    int level = velocityCount ? velocities[velocityCount - 1] : velocityLevel;
    velocityCount = velocityIndex = 0;
    for (;;) {
      in.spaces();
      const bool relative = in.peek() == '+' || in.peek() == '-';
      if (in.peek() != ',') {
        const int value = in.number();
        if (value == kMissing) break;
        if (!inRange(value, -127, 127)) return false;
        level = relative ? level + value : value;
        if (level < 0) level = 0;
        if (level > 127) level = 127;
      }
      if (velocityCount == sizeof(velocities)) return false;
      velocities[velocityCount++] = level;
      in.spaces();
      in.consume(',');
    }
    if (!velocityCount) return false;
    velocityEnabled = velocityCount > 1;
    if (!velocityEnabled) {
      velocityLevel = level;
      out->bytes({0xb9, static_cast<unsigned>(level)});
    }
    return !out->full;
  }

  void restoreVelocity() {
    if (temporaryVelocity) out->put(0x84);
    temporaryVelocity = false;
  }

  void applyVelocity() {
    restoreVelocity();
    if (!velocityEnabled || !velocityCount) return;
    out->bytes({0xb9, velocities[velocityIndex]});
    if (++velocityIndex == velocityCount) velocityIndex = 0;
  }

  void applyNoteVelocity(const NoteModifiers& modifiers, bool rest = false) {
    if (modifiers.velocity != kMissing) {
      out->bytes({modifiers.velocityCommand, static_cast<unsigned>(modifiers.velocity)});
      temporaryVelocity = true;
    } else if (rest) {
      restoreVelocity();
    } else {
      applyVelocity();
    }
  }

  int nextTupletStep() {
    return tupletTicks + (tupletNotes++ < tupletRemainder);
  }

  bool note(Input& in, int code) {
    const bool rest = code >= 0x80;
    const bool wait = code == 0xd0;
    if (code < 0) return false;
    bool tieBeforeExtension = false;
    const int ticks = inTuplet ? nextTupletStep() :
                      duration(in, length, rest ? nullptr : &tieBeforeExtension);
    NoteModifiers modifiers;
    if (ticks < 0 || (!wait && !readNoteModifiers(in, modifiers))) return false;
    applyNoteVelocity(modifiers, rest);
    if (ticks == 0) {
      in.spaces(true);
      const bool tied = in.consume('&') || tieBeforeExtension;
      out->bytes({tied ? 0xcdu : 0xadu, static_cast<unsigned>(code)});
      lastGate = 0;
      return !out->full;
    }
    // 原版は連符の音長を割り振る前に、絶対音長1の音符をタイにする。
    const bool tied = tieBeforeExtension || (!rest && (inTuplet ? length : ticks) == 1);
    const int on = wait ? 0 : tied ? 0xff : modifiers.gate ? modifiers.gate : defaultGate(ticks);
    wideGate = ticks > 254 || (!tied && on > 254);
    if (wideGate) {
      out->bytes({0xfe, static_cast<unsigned>(code)});
      out->word(ticks);
      lastGate = out->pos;
      out->word(tied ? 0xffff : on);
    } else {
      out->bytes({static_cast<unsigned>(code), static_cast<unsigned>(ticks)});
      lastGate = out->pos;
      out->put(on);
    }
    return !out->full;
  }

  bool octaveChange(int c) {
    octave += c == '<' ? 1 : -1;
    return inRange(octave, -1, 9);
  }

  int portamentoKey(Input& in, bool target) {
    for (;;) {
      // 原版は移動先の音を探す間、オクターブ切り替えの後も区切りを読み飛ばす。
      if (target) in.separators();
      else in.spaces();
      if (in.peek() != '<' && in.peek() != '>' && upper(in.peek()) != 'O') break;
      if (in.consume('O')) {
        octave = in.number();
        if (!inRange(octave, -1, 9)) return -1;
      } else if (!octaveChange(*in.p++)) {
        return -1;
      }
    }
    const int letter = upper(in.peek());
    if (!inRange(letter, 'A', 'G')) return -1;
    ++in.p;
    return pitch(in, letter);
  }

  bool groupedNoteTiming(Input& in, int& ticks, bool& explicitLength, NoteModifiers& modifiers) {
    in.spaces();
    const int next = in.peek();
    const bool specified = digit(next) || next == '*' || next == '$' || next == '%' ||
                           next == '.' || next == '^';
    if (specified || !explicitLength) {
      ticks = duration(in, length);
      if (ticks < 0) return false;
      modifiers.gate = 0;
      explicitLength = specified;
    }
    return readNoteModifiers(in, modifiers);
  }

  bool portamento(Input& in) {
    if (adpcm) return false;
    const int source = portamentoKey(in, false);
    if (!inRange(source, 0, 127)) return false;
    int innerLength = 0;
    bool explicitLength = false;
    NoteModifiers modifiers;
    if (!groupedNoteTiming(in, innerLength, explicitLength, modifiers)) return false;
    const int target = portamentoKey(in, true);
    if (!inRange(target, 0, 127)) return false;
    if (!groupedNoteTiming(in, innerLength, explicitLength, modifiers)) return false;
    while (in.peek() == '<' || in.peek() == '>') {
      if (!octaveChange(*in.p++)) return false;
      in.spaces();
    }
    if (!in.consume(')') || !innerLength) return false;
    in.spaces(true);
    // 括弧内は音符と同じ音長表記。括弧の後ろは * の有無にかかわらず絶対tick数。
    const bool hasStepPrefix = in.consume('*');
    const int explicitStep = in.number(true);
    if ((hasStepPrefix && explicitStep == kMissing) || (inTuplet && explicitStep != kMissing))
      return false;
    const int originalStep = explicitStep == kMissing ? innerLength : explicitStep;
    if (in.consume(',')) {
      in.spaces(true);
      in.consume('*');
      portamentoDelay = in.number(true);
    }
    if (!inRange(originalStep, 1, 32767) || !inRange(portamentoDelay, 0, originalStep - 1))
      return false;
    int step = originalStep;
    int delta = (target - source) * (midi ? 683 : 64);
    if (inTuplet) {
      const int assignedStep = nextTupletStep();
      if (out->data) {
        // 原版は連符の配分前に生成したポルタメントから移動量を逆算する。
        const int originalSlide = originalStep - portamentoDelay;
        const int magnitude = delta < 0 ? -delta : delta;
        const int fraction = ((magnitude % originalSlide) * 256 + originalSlide - 1) / originalSlide;
        const int displacement = magnitude / originalSlide * originalSlide +
                                 (fraction & 255) * originalSlide / 256;
        delta = delta < 0 ? -displacement : displacement;
        step = assignedStep;
      }
    }
    if (step <= portamentoDelay) return false;
    const int slideTicks = step - portamentoDelay;
    const int remainder = (delta < 0 ? -delta : delta) % slideTicks;
    const int fraction = (remainder * 256 + slideTicks - 1) / slideTicks;
    applyNoteVelocity(modifiers);
    out->bytes({0xe0, static_cast<unsigned>(source)});
    out->word(step);
    lastGate = out->pos;
    wideGate = true;
    const int gateTicks = originalStep == 1 ? 0xffff :
                          inTuplet ? defaultGate(slideTicks) :
                          modifiers.gate ? modifiers.gate : gate(in, step);
    if (gateTicks < 0) return false;
    out->word(gateTicks);
    out->word(portamentoDelay);
    out->word(delta / slideTicks);
    out->bytes({static_cast<unsigned>(fraction), delta < 0 ? 0xffu : 1u});
    return !out->full;
  }

  bool chord(Input& in) {
    if (adpcm) return false;
    const int savedOctave = octave;
    unsigned keys[8] = {255, 255, 255, 255, 255, 255, 255, 255};
    unsigned count = 0;
    int step = length;
    bool explicitLength = false;
    NoteModifiers modifiers;
    in.spaces();
    while (!in.done() && in.peek() != '\'') {
      const int c = upper(*in.p++);
      if (c == '<' || c == '>') {
        if (!octaveChange(c)) return false;
      } else if (c == 'O') {
        octave = in.number();
        if (!inRange(octave, -1, 9)) return false;
      } else {
        if (!inRange(c, 'A', 'G') || count == 8) return false;
        const int key = pitch(in, c);
        if (!inRange(key, 0, 127)) return false;
        keys[count++] = key;
        if (inTuplet) {
          if (!readNoteModifiers(in, modifiers)) return false;
        } else if (!groupedNoteTiming(in, step, explicitLength, modifiers)) {
          return false;
        }
      }
      in.spaces();
    }
    if (!in.consume('\'') || !count) return false;
    octave = savedOctave;
    in.spaces(true);
    if (!inTuplet) {
      const bool hasStepPrefix = in.consume('*');
      const int absolute = in.number(true);
      if (hasStepPrefix && absolute == kMissing) return false;
      if (absolute != kMissing) step = absolute;
    }
    if (in.consume(',')) {
      in.spaces(true);
      in.consume('*');
      chordDelay = in.number(true);
    }
    if (!inRange(step, 1, 65534) || !inRange(chordDelay, 0, 255) ||
        static_cast<int>(count - 1) * chordDelay >= step) return false;
    const bool tied = step == 1;
    if (inTuplet) {
      step = nextTupletStep();
      // 原版は連符の音長を割り振った後、和音のディレイを検証する。
      if (out->data && chordDelay >= step) return false;
    }
    applyNoteVelocity(modifiers);
    out->put(0xe2);
    out->word(step);
    lastGate = out->pos;
    wideGate = true;
    const int gateTicks = tied ? 0xffff : modifiers.gate ? modifiers.gate : gate(in, step);
    if (gateTicks < 0) return false;
    out->word(gateTicks);
    out->put(chordDelay);
    for (unsigned key : keys) out->put(key);
    return !out->full;
  }

  bool repeat(Input& in, int c) {
    if (inTuplet) return false;
    if (c == '|') in.spaces(true);
    if (c == '|' && in.consume(':')) {
      int count = in.number();
      if (count == kMissing) count = 2;
      if (!inRange(count, 1, 255) || repeatDepth == 8) return false;
      repeats[repeatDepth++] = {out->pos, 0, false, static_cast<unsigned>(count), 0};
      out->bytes({0xc1, 0xcf, static_cast<unsigned>(count)});
      return true;
    }
    if (c == '|') {
      const int iteration = in.number();
      // 原版では繰り返し外の分岐は、オフセット0のため通過する。
      if (!repeatDepth || repeats[repeatDepth - 1].finalEnding)
        return iteration == kMissing || inRange(iteration, 0, 255);
      Repeat& frame = repeats[repeatDepth - 1];
      if (!frame.exitOffset && frame.endingsLeft == 1 && iteration == static_cast<int>(frame.count)) {
        // 最終分岐の本文に入る時点でリピートを閉じる。末尾の :| は省略可能。
        if (out->pos + 2 - frame.start > 65535) return false;
        out->put(0xc2);
        out->word(out->pos + 1 - frame.start);
        frame.finalEnding = true;
        return true;
      }
      const bool skipLast = iteration == kMissing;
      if (!skipLast && !inRange(iteration, 0, 255)) return false;
      if (!skipLast && !frame.endingsLeft) frame.endingsLeft = frame.count;
      out->put(skipLast ? 0xc4 : 0xc3);
      if (!skipLast) out->put(iteration);
      // 原版は同じ段に次の分岐が現れると、直前の分岐先を 0 のまま残す。
      frame.exitOffset = out->pos;
      out->word(0);
      return true;
    }
    if (!in.consume('|')) return true;
    if (!repeatDepth) return false;
    Repeat& frame = repeats[repeatDepth - 1];
    if (frame.finalEnding) {
      --repeatDepth;
      return true;
    }
    if (out->pos + 2 - frame.start > 65535) return false;
    if (frame.exitOffset) {
      const size_t target = out->pos + 3;
      out->patchWord(frame.exitOffset, target - frame.exitOffset - 2);
    }
    out->put(0xc2);
    out->word(out->pos + 1 - frame.start);
    frame.exitOffset = 0;
    if (!frame.endingsLeft || !--frame.endingsLeft) --repeatDepth;
    return true;
  }

  bool bracket(Input& in) {
    if (inTuplet) return false;
    in.spaces(true);
    int command = 0;
    if (in.consume('!')) {
      if (debugMarkers) command = 11;
    } else if (in.consume('@')) {
      if (debugMarkers) command = 12;
    } else if (in.bracketWord("END")) {
      if (debugMarkers) command = 0xff;
    } else if (in.bracketWord("DO")) {
      command = 9;
    } else if (in.bracketWord("LOOP")) {
      command = 10;
    } else if (in.bracketWord("D.C.")) {
      command = 3;
    } else if (in.bracketWord("SEGNO") || in.consume('$')) {
      command = 4;
    } else if (in.bracketWord("D.S.")) {
      command = 5;
    } else if (in.bracketWord("CODA")) {
      command = 6;
    } else if (in.bracketWord("TOCODA") || in.consume('*')) {
      command = 7;
    } else if (in.bracketWord("FINE") || in.consume('^')) {
      command = 8;
    } else if (in.bracketWord("K.SIGN")) {
      for (int& offset : keySignature) offset = 0;
      int offset = 0;
      in.spaces();
      while (!in.done() && in.peek() != ']') {
        const int c = upper(*in.p++);
        if (c == '+' || c == '#') ++offset;
        else if (c == '-') --offset;
        else if (c == ',') offset = 0;
        else if (inRange(c, 'A', 'G') && inRange(offset, -127, 127))
          keySignature[c - 'A'] = offset;
        else return false;
        in.spaces();
      }
    } else {
      return false;
    }
    in.spaces();
    if (!in.consume(']')) return false;
    if (command == 0xff) out->put(0xff);
    else if (command) out->bytes({0xc0, static_cast<unsigned>(command)});
    return true;
  }

  bool directData(Input& in) {
    if (inTuplet) return false;
    do {
      const int value = in.number();
      if (!inRange(value, 0, 255)) return false;
      out->put(value);
      in.separators();
    } while (digit(in.peek()) || in.peek() == '$' || in.peek() == '%' ||
             in.peek() == '+' || in.peek() == '-');
    lastGate = 0;
    return !out->full;
  }

  bool workWrite(Input& in) {
    restoreVelocity();
    const int address = in.number(true);
    in.spaces(true);
    if (in.consume(',')) in.spaces(true);
    const int sign = in.peek();
    const int value = in.number(true);
    if (!inRange(address, 0, 255) || !inRange(value, -255, 255) ||
        ((sign == '+' || sign == '-') && value == 0)) return false;
    out->bytes({sign == '+' ? 0xd7u : sign == '-' ? 0xd8u : 0xd5u,
                static_cast<unsigned>(address), static_cast<unsigned>(value < 0 ? -value : value)});
    return !out->full;
  }

  bool velocity(int n, int sign, bool extended) {
    const bool relative = sign == '+' || sign == '-';
    if (relative && (!inRange(n, -127, 127) || n == 0)) return false;
    // ZMSC.HAS mml_atu0: u / @u の絶対指定は tst.b で下位バイトの符号だけを検査する。
    if (!relative && n != kMissing) {
      n &= 0xff;
      if (n >= 128) return false;
    }
    restoreVelocity();
    velocityEnabled = false;
    if (!extended && relative) {
      out->bytes({n > 0 ? 0xcau : 0xcbu, static_cast<unsigned>(n > 0 ? n : -n)});
      return true;
    }
    if (extended && relative) relativeVelocity = n;
    if (extended && (relative || n == kMissing)) {
      velocityLevel += relativeVelocity;
      if (velocityLevel < 0) velocityLevel = 0;
      if (velocityLevel > 127) velocityLevel = 127;
    } else if (n != kMissing) {
      velocityLevel = n;
    }
    out->bytes({0xb9, static_cast<unsigned>(velocityLevel)});
    return true;
  }

  bool aftertouch(Input& in) {
    in.spaces();
    if (!digit(in.peek()) && in.peek() != '+' && in.peek() != '-' &&
        in.peek() != '$' && in.peek() != '%' && in.peek() != ',') {
      out->bytes({0xbe, 0});
      return true;
    }
    int level = velocityLevel;
    int previous = -1;
    uint8_t levels[8];
    for (uint8_t& entry : levels) {
      in.spaces();
      const bool relative = in.peek() == '+' || in.peek() == '-';
      const int value = in.number();
      entry = 0xff;  // 省略時と前回と同じ値はその区間の音量を保持。
      if (value != kMissing) {
        if (!relative && !inRange(value, 0, 127)) return false;
        level = relative ? level + value : value;
        if (level < 0) level = 0;
        else if (level > 127) level = 127;
        if (level != previous) entry = previous = level;
      }
      in.spaces();
      in.consume(',');
    }
    Input extra = in;
    if (extra.number() != kMissing) return false;
    bool allZero = levels[0] == 0;
    for (unsigned i = 1; i < sizeof(levels); ++i) allZero &= levels[i] == 0xff;
    if (allZero) out->bytes({0xbe, 0});
    else {
      out->put(0xe3);
      for (uint8_t entry : levels) out->put(entry);
    }
    return !out->full;
  }

  bool pitchModulation(Input& in, int first) {
    if (adpcm || (first != kMissing && !inRange(first, -32768, 32767))) return false;
    const auto hasNextLevel = [&in] {
      in.spaces();
      Input probe = in;
      return in.consume(',') || probe.number() != kMissing;
    };
    if (!hasNextLevel()) {
      if (first == kMissing || first == 0) out->bytes({0xbb, 0});
      else {
        out->put(0xe6);
        out->word(first);
      }
      return true;
    }

    int levels[8] = {};
    unsigned mask = 0;
    if (first != kMissing) {
      levels[0] = first;
      mask = 1;
    }
    // 原版の $EE。省略した段と、直前と同じ振幅の段は変更しない。
    for (unsigned i = 1; i < 8; ++i) {
      in.spaces();
      const int sign = in.peek();
      const int value = in.number();
      if (value != kMissing) {
        const int level = sign == '+' || sign == '-' ? levels[i - 1] + value : value;
        if (!inRange(level, -32768, 32767)) return false;
        levels[i] = level;
        if (level != levels[i - 1]) mask |= 1u << i;
      }
      if (!hasNextLevel()) break;
      if (i == 7) return false;
    }
    if (!levels[0] && mask == 1) {
      out->bytes({0xbb, 0});
    } else {
      out->bytes({0xee, mask});
      for (int level : levels) out->word(level);
    }
    return !out->full;
  }

  bool amplitudeModulation(Input& in, int first) {
    if (adpcm || (first != kMissing && !inRange(first, -127, 127))) return false;
    in.spaces(true);
    const bool comma = in.consume(',');
    in.spaces(true);
    Input next = in;
    if (!(comma && first == kMissing) && in.peek() != ',' && next.number(true) == kMissing) {
      if (first == kMissing || first == 0) out->bytes({0xbc, 0});
      else out->bytes({0xae, static_cast<uint8_t>(first)});
      return true;
    }

    uint8_t levels[8] = {};
    unsigned mask = first == kMissing ? 0 : 1;
    int previous = first == kMissing ? 0 : first;
    levels[0] = static_cast<uint8_t>(previous);
    for (unsigned i = 1; i < sizeof(levels); ++i) {
      in.spaces(true);
      const int sign = in.peek();
      const int value = in.number(true);
      const int level = value == kMissing ? 0 : value + ((sign == '+' || sign == '-') ? previous : 0);
      if (!inRange(level, -127, 127)) return false;
      if (value != kMissing && level != previous) mask |= 1u << i;
      levels[i] = static_cast<uint8_t>(level);
      previous = level;
      in.spaces(true);
      Input remaining = in;
      if (!in.consume(',') && remaining.number(true) == kMissing) break;
      if (i + 1 == sizeof(levels)) return false;
    }
    if (levels[0] == 0 && mask == 1) {
      out->bytes({0xbc, 0});
    } else {
      out->bytes({0xef, mask});
      for (const uint8_t level : levels) out->put(level);
    }
    return !out->full;
  }

  int nextParameter(Input& in, uint32_t limit = UINT16_MAX) {
    in.spaces(true);
    in.consume(',');
    return in.number(true, limit);
  }

  bool midiSetting(Input& in, int c, bool extended, int n) {
    if (!midi && !(extended && c == 'I')) return false;
    switch (c) {
      case 'I': {
        if (extended) {
          const int device = nextParameter(in);
          const int model = nextParameter(in);
          if (!inRange(n, 0, 127) || !inRange(device, 0, 127) || !inRange(model, 0, 127))
            return false;
          out->bytes({0xeb, static_cast<unsigned>(n), static_cast<unsigned>(device),
                      static_cast<unsigned>(model)});
        } else if (n > 127) {
          out->bytes({0xd3, static_cast<unsigned>(n >> 7) & 127, static_cast<unsigned>(n) & 127});
        } else {
          const int low = nextParameter(in);
          if ((n != kMissing && n < 0) || (low != kMissing && !inRange(low, 0, 127))) return false;
          out->bytes({0xd3, n == kMissing ? 0u : static_cast<unsigned>(n),
                      low == kMissing ? 0u : static_cast<unsigned>(low)});
        }
        return true;
      }
      case 'M': case 'E': {
        const int second = nextParameter(in);
        const int third = c == 'E' ? nextParameter(in) : kMissing;
        if (n == kMissing && second == kMissing && third == kMissing) return false;
        if ((n != kMissing && !inRange(n, 0, c == 'M' ? 2 : 127)) ||
            (second != kMissing && !inRange(second, 0, c == 'M' ? 1 : 127)) ||
            (third != kMissing && !inRange(third, 0, 127))) return false;
        out->bytes({c == 'M' ? 0x99u : 0xedu,
                    n == kMissing ? 255u : static_cast<unsigned>(n),
                    second == kMissing ? 255u : static_cast<unsigned>(second)});
        if (c == 'E') out->put(third == kMissing ? 255u : static_cast<unsigned>(third));
        return true;
      }
      case 'G':
        if (!inRange(n, 0, 127)) return false;
        out->bytes({0xa8, static_cast<unsigned>(n)});
        return true;
      case 'J':
        out->bytes({0xc5, n == kMissing ? 0u : static_cast<unsigned>(n)});
        return true;
      default:
        return false;
    }
  }

  bool midiData(Input& in, int c, bool extended) {
    if (!midi || (inTuplet && c == 'X')) return false;
    const unsigned command = c == 'Y' ? 0xd2 : extended ? 0xec : 0xea;
    out->put(command);
    const size_t size = out->pos;
    if (command == 0xec) out->word(0);
    const size_t start = out->pos;
    unsigned checksum = 0;
    if (!writeMidiBytes(*out, in, command == 0xec ? 255 : 127, true, checksum, true)) return false;
    const size_t count = out->pos - start;
    if (!count || count > 65535) return false;
    if (command == 0xec) {
      out->patchWord(size, count);
    } else if (command == 0xea) {
      out->bytes({(128u - checksum) & 127u, 0xff});
    } else if (count == 3) {
      out->put(0xff);
    } else if (count != 4) {
      return false;
    }
    return !out->full;
  }

  bool detune(Input& in, int source, bool midiUnits) {
    if (source == kMissing) {
      out->bytes({0xbd, 0});
      return true;
    }
    const int min = midiUnits ? -8192 : -6144;
    const int max = midiUnits ? 8191 : 6144;
    if (!inRange(source, min, max)) return false;
    const auto midiDetune = [](int fm) {
      const int scaled = fm * 683;
      const int midi = (scaled - (scaled < 0 ? 63 : 0)) / 64;
      return midi < -8192 ? -8192 : midi > 8191 ? 8191 : midi;
    };
    const int fmSource = midiUnits ? source * 64 / 683 : source;
    const int midiSource = midiUnits ? source : midiDetune(source);
    const int target = nextParameter(in);
    if (target == kMissing) {
      out->put(0xd1);
      out->word(fmSource);
      out->word(midiSource);
      return true;
    }
    if (!inRange(target, min, max)) return false;
    const int delay = nextParameter(in);
    if (delay != kMissing) {
      if (!inRange(delay, 0, 32767)) return false;
      bendDelay = delay;
    }
    const int fmTarget = midiUnits ? target * 64 / 683 : target;
    const int midiTarget = midiUnits ? target : midiDetune(target);
    if (midiTarget == midiSource) return false;
    out->put(0xe1);
    out->word(fmSource);
    out->word(fmTarget - fmSource);
    out->word(midiSource);
    out->word(midiTarget - midiSource);
    out->word(bendDelay);
    out->put(midiTarget > midiSource ? 1 : 0xff);
    return true;
  }

  bool setting(Input& in, int c, bool extended) {
    static constexpr unsigned volume[] = {
        85, 87, 90, 93, 95, 98, 101, 103, 106, 109, 111, 114, 117, 119, 122, 125, 127};
    if (c == 'Z') return extended ? aftertouch(in) : velocitySequence(in);
    if (c == 'X' || (extended && c == 'Y')) return midiData(in, c, extended);
    if (c == 'L') {
      if (inTuplet) return false;
      in.spaces();
      const bool absolute = !extended && in.consume('*');
      const int n = in.number();
      if (!inRange(n, extended || absolute ? 0 : 1, extended || absolute ? 65534 : whole))
        return false;
      const int ticks = durationSuffix(in, extended || absolute ? n : whole / n, length);
      if (ticks < 0) return false;
      length = ticks;
      return true;
    }
    in.spaces(true);
    const int sign = in.peek();
    const bool wideNumber = c == 'T' || c == 'U' || c == '=' || c == 'H' ||
                            (c == 'I' && !extended && midi) || (c == 'J' && extended);
    const int n = in.number(true, wideNumber ? INT32_MAX : UINT16_MAX);
    switch (c) {
      case '@':
      case 'I':
        if (c == 'I' && (extended || midi)) return midiSetting(in, c, extended, n);
        if (!inRange(n, 1, adpcm ? 4 : midi ? 128 : 200)) return false;
        out->bytes({0xa0, static_cast<unsigned>(n)});
        return true;
      case 'O':
        if (extended) {
          if (n == kMissing) out->put(0x82);
          else if (inRange(n, 0, 31)) out->bytes({0xa5, static_cast<unsigned>(0x80 | n)});
          else return false;
          return true;
        }
        if (!inRange(n, -1, 9)) return false;
        octave = n;
        return true;
      case 'Q': {
        if (inTuplet) return false;
        if (!extended) {
          if (!inRange(n, 0, 8)) return false;
          quantize = n;
          return true;
        }
        if (n != kMissing) {
          if (!inRange(n, 0, 32768)) return false;
          quantize = n == 0 ? 8 : -n;
          if (n == 0) return true;
        }
        // @Qn はキーオフを n tick 早める。第2引数で固定長モードを切り替える。
        const int mode = nextParameter(in, INT32_MAX);
        if (mode != kMissing) fixedGate = mode != 0;
        return true;
      }
      case 'P':
        if (extended) {
          if (!inRange(n, -127, 127)) return false;
          out->bytes({sign == '+' ? 0xc8u : sign == '-' ? 0xc9u : 0xb4u,
                      static_cast<unsigned>(n < 0 ? -n : n)});
        } else {
          if (!inRange(n, 0, 3)) return false;
          out->put(0xb0 + n);
        }
        return true;
      case 'U':
        return velocity(n, sign, extended);
      case 'V': {
        if (!inRange(n, 0, extended ? 127 : 16)) return false;
        restoreVelocity();
        int level = n;
        if (!extended) level = adpcm || midi ? (n ? n * 8 - 1 : 0) : volume[n];
        if (!adpcm && !midi) level = level * fmMasterVolume / 255;
        if (!midi) velocityLevel = level;
        out->bytes({0xb6, static_cast<unsigned>(127 - level)});
        return true;
      }
      case 'W':
      case 'J':
        if (extended) return c == 'J' && midiSetting(in, c, true, n);
        if (c == 'W' && n == kMissing) {
          out->put(0x83);
          return true;
        }
        if (!inRange(n, 1, kTrackCount)) return false;
        // トラックを詰めた後も ZMS で指定された相手に届くようにする。
        if (trackNumbers[n - 1] != 0xff)
          out->bytes({c == 'W' ? 0xafu : 0xceu, trackNumbers[n - 1]});
        return true;
      case 'T':
        if (sign == '+' || sign == '-') {
          if (n == kMissing) return false;
          const unsigned increase = extended ? 0x92 : 0x94;
          out->put(sign == '+' ? increase : increase + 1);
          out->word(n < 0 ? -n : n);
          return true;
        }
        if (extended ? n < 0 : !inRange(n, ZMUSIC_MIN_TEMPO, ZMUSIC_MAX_TEMPO)) return false;
        out->put(extended ? 0x90 : 0x91);
        out->word(n);
        return true;
      case 'R':
        if (!extended) return false;
        out->bytes({0xac, n == kMissing || n == 0 ? 0u : 255u});
        return true;
      case 'M':
        return extended ? pitchModulation(in, n) : midiSetting(in, c, false, n);
      case 'E': case 'G':
        return extended && midiSetting(in, c, true, n);
      case 'A':
        return extended && amplitudeModulation(in, n);
      case 'C': {
        if (!extended) return false;
        const int reset = nextParameter(in, INT32_MAX);
        const int initial = nextParameter(in);
        if ((n == kMissing && reset == kMissing && initial == kMissing) ||
            (n != kMissing && !inRange(n, 0, 127)) ||
            (initial != kMissing && !inRange(initial, 0, 127))) return false;
        const int resetValue = reset == kMissing ? 255 : (inRange(reset, 0, 127) ? reset : 128);
        out->bytes({0x9a, static_cast<uint8_t>(n == kMissing ? 255 : n),
                    static_cast<uint8_t>(resetValue),
                    static_cast<uint8_t>(initial == kMissing ? 255 : initial)});
        return true;
      }
      case 'K':
        if (!extended) {
          if (!inRange(n, -127, 127)) return false;
          transpose = n;
          return true;
        }
        [[fallthrough]];
      case 'B':
        return extended && !adpcm && detune(in, n, c == 'B');
      case '=':
        if (adpcm) return false;
        velocityEnabled = n != kMissing && (n & 16) != 0 && velocityCount != 0;
        out->bytes({0xc7, n == kMissing ? 0u : static_cast<unsigned>(n)});
        return true;
      case 'N': {
        if (!inRange(n, 1, 32)) return false;
        const int channel = channelNumber(n, !extended && midiChannelBase);
        adpcm = isAdpcm(channel);
        midi = isMidi(channel);
        out->bytes({0xa3, static_cast<unsigned>(channel)});
        return true;
      }
      case 'S':
      case 'H': {
        if (adpcm) return false;
        const bool delay = extended && c == 'H';
        const bool omittedDelay = delay && n == kMissing && in.peek() == ',';
        const int second = nextParameter(in, !extended && c == 'H' ? INT32_MAX : UINT16_MAX);
        if (n == kMissing && second == kMissing && !omittedDelay) return false;
        if (extended || c == 'S') {
          const int min = extended && c == 'S' ? 1 : 0;
          const int max = extended ? (c == 'S' ? 16383 : 65534) : 31;
          if ((n != kMissing && !inRange(n, min, max)) ||
              (second != kMissing && !inRange(second, min, max))) return false;
        }
        if (extended) {
          const unsigned omitted = c == 'S' ? 0 : 0xffff;
          out->put(c == 'S' ? 0xd6 : 0xe8);
          out->word(n == kMissing ? omitted : n);
          out->word(second == kMissing ? omitted : second);
        } else if (c == 'S') {
          if (inRange(n, 4, 7) || inRange(second, 4, 7)) return false;
          out->bytes({0x98, static_cast<uint8_t>(n == kMissing ? 255 : n),
                      static_cast<uint8_t>(second == kMissing ? 255 : second)});
        } else {
          out->bytes({0x9c, n == kMissing ? 255u : n != 0, second == kMissing ? 255u : second != 0});
        }
        return true;
      }
      case 'F':
        if (!extended || (n != kMissing && !inRange(n, 0, 31))) return false;
        out->bytes({0xa9, static_cast<unsigned>(n == kMissing ? 4 : n)});
        return true;
      case 'D':
        if (!extended) return false;
        out->bytes({0xa7, n == kMissing || n == 0 ? 0u : 127u});
        return true;
      case 'Y': {
        if (extended || !inRange(n, 0, 255)) return false;
        restoreVelocity();
        in.separators();
        const int value = in.number();
        if (midi) {
          if (!inRange(value, 0, 255)) return false;
          out->bytes({0xb5, static_cast<unsigned>(n), static_cast<unsigned>(value)});
          return true;
        }
        if (n == 2) {
          if (!inRange(value, 0, 511)) return false;
          out->put(0x9b);
          out->word(value);
          return true;
        }
        if (!inRange(value, 0, 255)) return false;
        switch (n) {
          case 3: out->bytes({0xb7, static_cast<unsigned>(value & 3)}); break;
          case 13: out->bytes({0xa2, value < 4 ? static_cast<unsigned>(value) : 4u}); break;
          case 14: out->bytes({0xb8, static_cast<unsigned>(value)}); break;
          case 15:
            if (value & 0x80) out->bytes({0xa5, static_cast<unsigned>(value)});
            else out->put(0x82);
            break;
          default:
            if (n == 8 && value < 8) {
              out->put(0xbf);
            } else if (inRange(n, 0x30, 0x37)) {
              const int fraction = value >> 2;
              out->put(0xd1);
              out->word(fraction - 5);
              out->word(fraction * 683 / 64);
            } else {
              out->bytes({0xb5, static_cast<unsigned>(n), static_cast<unsigned>(value)});
            }
            break;
        }
        return true;
      }
      case '~':
      case '_': {
        if (extended || (n != kMissing && !inRange(n, 0, 127))) return false;
        restoreVelocity();
        if (n != kMissing) relativeVolume = n;
        int repetitions = 1;
        in.spaces(true);
        while (in.peek() == c) {
          Input next = in;
          ++next.p;
          Input argument = next;
          if (argument.number(true) != kMissing) break;
          in = next;
          in.spaces(true);
          ++repetitions;
        }
        const int amount = relativeVolume * repetitions;
        const int change = adpcm || midi ? amount : amount * fmMasterVolume / 255;
        if (!midi) {
          velocityLevel += c == '~' ? change : -change;
          if (velocityLevel < 0) velocityLevel = 0;
          else if (velocityLevel > 127) velocityLevel = 127;
        }
        const unsigned command = (relativeVolumeIsVelocity ? 0xcau : 0xaau) + (c == '_');
        out->bytes({command, static_cast<unsigned>(change)});
        return true;
      }
      case '\\':
        if (extended || (n != kMissing && !inRange(n, -85, 85))) return false;
        out->bytes({0xa6, n == kMissing ? 0u : static_cast<unsigned>(n)});
        return true;
      default:
        return false;
    }
  }

  bool tuplet(Input& in) {
    // 最初の音符より前の重複した { は、設定命令を保ったまま連符の開始位置を更新する。
    if (inTuplet) return tupletNotes == 0;
    const uint8_t* start = in.p;
    while (!in.done() && in.peek() != '}') {
      if (in.peek() == '/')
        in.line();
      else
        ++in.p;
    }
    if (!in.consume('}')) return false;
    const uint8_t* end = in.p - 1;
    const int ticks = duration(in, length);
    if (ticks <= 0) return false;

    Output countOutput(nullptr, 262144);
    Track counter = *this;
    counter.out = &countOutput;
    counter.inTuplet = true;
    counter.tupletTicks = 1;
    Input body = {start, end};
    if (!counter.sequence(body) || !inRange(counter.tupletNotes, 1, ticks)) return false;
    inTuplet = true;
    tupletNotes = 0;
    tupletTicks = ticks / counter.tupletNotes;
    tupletRemainder = ticks % counter.tupletNotes;
    body.p = start;
    const bool ok = sequence(body);
    inTuplet = false;
    tupletNotes = tupletTicks = tupletRemainder = 0;
    return ok;
  }

  bool token(Input& in) {
    const int c = upper(*in.p++);
    if (inRange(c, 'A', 'G')) {
      const int key = pitch(in, c);
      return inRange(key, 0, 127) && note(in, key);
    }
    switch (c) {
      case 'R': return note(in, 0x80);
      case '<': case '>': return octaveChange(c);
      case '|': case ':': restoreVelocity(); return repeat(in, c);
      case '[': restoreVelocity(); return bracket(in);
      case ';': restoreVelocity(); return directData(in);
      case '?': return workWrite(in);
      case '"': return setting(in, 'J', true);
      case '{': return tuplet(in);
      case '(': return portamento(in);
      case '\'': return chord(in);
      case '&':
        if (!lastGate) return false;
        if (wideGate) out->patchWord(lastGate, 0xffff);
        else if (out->data && !out->full) out->data[lastGate] = 0xff;
        return true;
      case '`': out->put(0xbf); return true;
      case '@': {
        in.spaces(true);
        const int next = upper(in.peek());
        if (!inRange(next, 'A', 'Z')) return setting(in, '@', false);
        ++in.p;
        if (next == 'W') return note(in, 0xd0);
        return setting(in, next, true);
      }
      default: return setting(in, c, false);
    }
  }

  bool sequence(Input& in) {
    for (in.spaces(); !in.done(); in.spaces()) {
      if (!token(in) || out->full) return false;
    }
    return true;
  }
};

struct Compiler {
  enum RolandSetup {
    Exclusive, Sc55Init, Sc55Reverb, Sc55Chorus, Sc55Reserve,
    Mt32Init, Mt32Patch, Mt32Reserve, Mt32Reverb, Mt32PartSetup
  };
  enum DeviceCommand {
    Sc55Part, Sc55Drum, Sc55Display, Sc55Print,
    Mt32Drum, Mt32Common, Mt32Partial, Mt32Print,
    U220Setup, U220Common, U220Drum, U220Part, U220Timbre, U220DrumInst, U220Print,
    M1Channels, M1Part, M1Effect, M1Print, M1Send
  };
  Input source;
  Output writer;
  int channel[kTrackCount];
  uint8_t assignmentOrder[kTrackCount];
  unsigned assignmentCount = 0;
  uint8_t trackNumbers[kTrackCount];
  bool hasMml[kTrackCount] = {};
  bool hasVoices = false;
  bool hasSetup = false;
  bool hasMidiSetup = false;
  int fmMasterVolume = 255;
  int sc55Device = 0x10;
  int mt32Device = 0x10;
  int u220Device = 0x10;
  int m1Device = 0x30;
  uint8_t m1Song[96] = {};
  uint8_t m1Effects[25] = {
      0x0b, 0, 0x1e, 0x1e, 0x19, 0x19, 0, 0, 0x1f, 0x3c, 9, 3, 0,
      0x0a, 0, 0, 0, 0x1a, 0, 0x28, 0x32, 0x1c, 0, 0, 0};
  int rolandDevice = 0x10;
  int rolandModel = 0x16;
  bool unassignedMml = false;
  bool midiChannelBase = false;
  int sampleBank = 0;
  const uint8_t* errorAt = nullptr;
  const char* error = nullptr;

  Compiler(Input input, uint8_t* dest, size_t capacity) : source(input), writer(dest, capacity) {
    for (int& ch : channel) ch = -1;
  }

  bool fail(const uint8_t* at, const char* reason) {
    errorAt = at;
    error = writer.full ? "ZMD2 output exceeds capacity" : reason;
    return false;
  }

  int controlType(Input in) {
    if (!in.consume('(')) return 0;
    in.spaces();
    const int c = upper(in.peek());
    if (in.done()) return 0;
    ++in.p;
    if (c == 'B' || c == 'O') {
      in.number(false, INT32_MAX);
      in.spaces();
      return in.peek() == ')' ? c : 0;  // 継続行の (bc) や (o4ga) はポルタメント。
    }
    if (c == 'A') {
      in.spaces();
      if (in.word("FM") || in.word("ADPCM") || in.word("PCM") || in.word("MIDI")) return c;
      if (in.number() != kMissing) {
        in.spaces();
        if (in.consume(',') && in.number() != kMissing) {
          in.spaces();
          if (in.peek() == ')') return c;
        }
      }
      return 0;  // (a... はポルタメントの場合もある。
    }
    if (c == 'C' || c == 'D' || c == 'E' || c == 'F') {
      do {
        in.number();
        in.spaces();
      } while (in.consume(','));
      return in.peek() == ')' ? c : 0;
    }
    return strchr("IMPQRSTUVXZ@", c) ? c : 0;
  }

  bool commonMidiData(Input& in, bool exclusive, bool emit) {
    Output counter(nullptr, writer.capacity);
    Output& out = emit ? writer : counter;
    out.put(0x18);
    const size_t lengthOffset = out.pos;
    out.word(0);
    if (exclusive) out.put(0xf0);
    if (exclusive) {
      in.separators();
      while (!in.done() && in.peek() != '}') {
        if (in.peek() == '"' || in.peek() == '\'') {
          const int quote = *in.p++;
          while (!in.done() && in.peek() != quote && in.peek() != '\r' && in.peek() != '\n')
            out.put(*in.p++);
          if (!in.consume(quote)) return false;
        } else {
          const int value = in.number();
          if (!inRange(value, 0, 65535)) return false;
          if (value > 127) out.put(value >> 7);
          out.put(value & 127);
        }
        in.separators();
      }
    } else {
      unsigned checksum = 0;
      if (!writeMidiBytes(out, in, 255, false, checksum)) return false;
      if (!in.done() && in.peek() != '}') return false;
    }
    const size_t length = out.pos - lengthOffset - 2 - (exclusive ? 1 : 0);
    if (exclusive) out.put(0xf7);
    const size_t size = length + (exclusive ? 2 : 0);
    if (out.full || size > 65535) return false;
    if (!length) {
      out.pos = lengthOffset - 1;
    } else {
      out.patchWord(lengthOffset, size);
      if (emit) hasMidiSetup = true;
    }
    return true;
  }

  bool directive(Input& in, bool emit) {
    static constexpr struct {
      const char* name;
      DeviceCommand command;
    } deviceCommands[] = {
        {"SC55_PART_SETUP", Sc55Part}, {"SC55_DRUM_SETUP", Sc55Drum},
        {"SC55_DISPLAY", Sc55Display}, {"SC55_PRINT", Sc55Print},
        {"MT32_DRUM_SETUP", Mt32Drum}, {"MT32_COMMON", Mt32Common},
        {"MT32_PARTIAL", Mt32Partial}, {"MT32_PRINT", Mt32Print},
        {"U220_SETUP", U220Setup}, {"U220_COMMON", U220Common},
        {"U220_DRUM_SETUP", U220Drum}, {"U220_PART_SETUP", U220Part},
        {"U220_TIMBRE", U220Timbre}, {"U220_DRUM_INST", U220DrumInst},
        {"U220_PRINT", U220Print}, {"M1_MIDI_CH", M1Channels},
        {"M1_PART_SETUP", M1Part}, {"M1_EFFECT_SETUP", M1Effect},
        {"M1_PRINT", M1Print}, {"SEND_TO_M1", M1Send}};
    for (const auto& entry : deviceCommands) {
      if (in.word(entry.name)) return deviceDirective(in, emit, entry.command);
    }
    if (in.word("PRINT")) {
      const uint8_t* message;
      size_t length;
      if (!quotedText(in, message, length, true)) return false;
      if (emit) {
        hasSetup = true;
        writer.put(0x61);
        for (size_t i = 0; i < length; ++i) writer.put(message[i]);
        writer.bytes({0x0d, 0x0a, 0});
      }
      return !writer.full;
    }
    if (in.word("WAVE_FORM")) return waveform(in, emit);
    if (in.word("FM_VSET")) return voice(in, '@', true, emit);
    if (in.word("ROLAND_EXCLUSIVE")) return rolandSetup(in, emit, Exclusive);
    if (in.word("SC55_INIT")) return rolandSetup(in, emit, Sc55Init);
    if (in.word("MT32_INIT")) return rolandSetup(in, emit, Mt32Init);
    if (in.word("SC55_REVERB")) return rolandSetup(in, emit, Sc55Reverb);
    if (in.word("SC55_CHORUS")) return rolandSetup(in, emit, Sc55Chorus);
    if (in.word("SC55_V_RESERVE")) return rolandSetup(in, emit, Sc55Reserve);
    if (in.word("MT32_PATCH")) return rolandSetup(in, emit, Mt32Patch);
    if (in.word("MT32_P_RESERVE")) return rolandSetup(in, emit, Mt32Reserve);
    if (in.word("MT32_REVERB")) return rolandSetup(in, emit, Mt32Reverb);
    if (in.word("MT32_PART_SETUP")) return rolandSetup(in, emit, Mt32PartSetup);
    const bool exclusive = in.word("EXCLUSIVE");
    if (exclusive || in.word("MIDI_DATA")) {
      return openParameters(in) && commonMidiData(in, exclusive, emit) && in.consume('}');
    }
    const uint8_t* start = in.p;
    in.line();
    Input args = {start, in.p};
    args.spaces();
    if (args.word("FM_MASTER_VOLUME")) {
      const int volume = args.number();
      args.spaces();
      if (!inRange(volume, 0, 255) || !args.done()) return false;
      if (!emit) fmMasterVolume = volume;
      return true;
    }
    if (args.word("COMMENT")) {
      args.spaces();
      if (emit && !args.done()) {
        const bool quoted = args.consume('"');
        const uint8_t* text = args.p;
        while (!args.done() && (!quoted || args.peek() != '"')) ++args.p;
        if (quoted && !args.consume('"')) return false;
        const uint8_t* end = quoted ? args.p - 1 : args.p;
        writer.put(0x7f);
        for (; text < end; ++text) writer.put(*text);
        writer.put(0);
      }
      return true;
    }
    if (args.word("ADPCM_BANK")) {
      const int bank = args.number();
      args.spaces();
      if (!inRange(bank, 1, ZMUSIC_ZPD_SAMPLES / 128) || !args.done()) return false;
      sampleBank = (bank - 1) * 128;
      return true;
    }
    if (args.word("ERASE")) {
      // ZPCNV の指示。ZMS のコンパイルでは何も出力しない。
      return true;
    }
    if (args.consume('O')) {
      const int key = sampleKey(args);
      return sampleFile(args, emit, key);
    }
    const bool blockData = args.word("ADPCM_BLOCK_DATA");
    const bool midiDump = !blockData && args.word("MIDI_DUMP");
    if (!blockData && !midiDump && !args.word("ADPCM_LIST")) return false;
    args.spaces();
    if (args.consume('=')) args.spaces();
    const bool quoted = args.consume('"');
    const uint8_t* name = args.p;
    while (!args.done() && (quoted ? args.peek() != '"' : args.peek() > ' ')) ++args.p;
    const uint8_t* end = args.p;
    if (name == end || (quoted && !args.consume('"'))) return false;
    if (emit) {
      if (midiDump) hasMidiSetup = true;
      else hasSetup = true;
      writer.put(blockData ? 0x63 : midiDump ? 0x62 : 0x60);
      for (; name < end; ++name) writer.put(*name);
      writer.put(0);
    }
    return true;
  }

  bool quotedText(Input& in, const uint8_t*& message, size_t& length, bool multiline = false) {
    in.spaces();
    const int quote = in.peek();
    if (quote != '"' && quote != '\'') return false;
    message = ++in.p;
    while (!in.done() && in.peek() != quote &&
           (multiline || (in.peek() != '\r' && in.peek() != '\n')))
      ++in.p;
    length = in.p - message;
    return in.consume(quote);
  }

  bool openParameters(Input& in) {
    in.separators();
    if (in.consume('=')) in.spaces();
    return in.consume('{');
  }

  bool numericParameters(Input& in, uint8_t* data, size_t minimum, size_t maximum,
                         size_t& size) {
    size = 0;
    for (in.separators(); !in.consume('}'); in.separators()) {
      const int value = in.number();
      if (size >= maximum || !inRange(value, -128, 255)) return false;
      data[size++] = value;
    }
    return size >= minimum;
  }

  bool deviceId(Input& in, bool emit, int& saved) {
    in.separators();
    const int id = in.number();
    if (id == kMissing) return true;
    if (!inRange(id, 0, 127)) return false;
    if (emit) saved = id;
    return true;
  }

  bool emitMidi(const Output& payload, bool emit) {
    if (payload.full) return false;
    if (emit && payload.pos) {
      hasMidiSetup = true;
      writer.put(0x18);
      writer.word(payload.pos);
      for (size_t i = 0; i < payload.pos; ++i) writer.put(payload.data[i]);
    }
    return !writer.full;
  }

  void rolandPacket(Output& out, unsigned device, unsigned model, unsigned address,
                    const uint8_t* data, size_t size) {
    const unsigned high = address >> 16;
    const unsigned middle = (address >> 8) & 255;
    const unsigned low = address & 255;
    out.bytes({0xf0, 0x41, device, model, 0x12, high, middle, low});
    unsigned checksum = high + middle + low;
    for (size_t i = 0; i < size; ++i) {
      checksum += data[i];
      out.put(data[i]);
    }
    const unsigned tail = 128 - (checksum & 127);
    out.bytes({tail & 127, 0xf7});
  }

  unsigned midiChannel(unsigned channel) { return inRange(channel, 1, 16) ? channel - 1 : 16; }

  unsigned rolandOffset(unsigned offset) { return ((offset & ~127u) << 1) | (offset & 127u); }

  bool sc55Parameters(Input& in, DeviceCommand command, Output& out, int first, int second) {
    if (!openParameters(in)) return false;
    if (command == Sc55Display) {
      uint8_t pixels[64];
      in.separators();
      for (unsigned row = 0; row < 16; ++row, in.separators()) {
        const int value = in.number();
        if (!inRange(value, 0, 65535)) return false;
        pixels[row] = (value >> 11) & 31;
        pixels[row + 16] = (value >> 6) & 31;
        pixels[row + 32] = (value >> 1) & 31;
        pixels[row + 48] = (value & 1) << 4;
      }
      if (!in.consume('}')) return false;
      rolandPacket(out, sc55Device, 0x45, 0x100100, pixels, sizeof(pixels));
      return true;
    }
    uint8_t data[119];
    size_t size;
    if (!numericParameters(in, data, 0, command == Sc55Part ? sizeof(data) : 8, size))
      return false;
    if (!size) return true;
    if (command == Sc55Drum) {
      const unsigned start = 0x410100 + (first << 12) + second;
      for (size_t i = 0; i < size; ++i)
        rolandPacket(out, sc55Device, 0x42, start + i * 0x100, data + i, 1);
      return true;
    }
    static constexpr struct { unsigned end, skip; } ranges[] = {
        {0x1017, 0}, {0x1019, 0}, {0x1023, 0x0d}, {0x1038, 8}, {0x104c, 0x0fb4},
        {0x200b, 5}, {0x201b, 5}, {0x202b, 5}, {0x203b, 5}, {0x204b, 5}};
    const unsigned part = first == 10 ? 0 : first > 10 ? first - 1 : first;
    unsigned address = 0x401002 | (part << 8);
    size_t start = 0;
    data[0] = midiChannel(data[0]);
    for (const auto& range : ranges) {
      const size_t count = range.end - (address & 0xf0ff);
      if (count > size - start) break;
      rolandPacket(out, sc55Device, 0x42, address, data + start, count);
      start += count;
      address += count + range.skip;
      if (start == size) break;
    }
    if (start < size) rolandPacket(out, sc55Device, 0x42, address, data + start, size - start);
    return true;
  }

  bool mt32Parameters(Input& in, DeviceCommand command, Output& out, int first, int second) {
    if (!openParameters(in)) return false;
    uint8_t data[58];
    size_t prefix = 0;
    if (command == Mt32Common) {
      const uint8_t* name;
      size_t length;
      if (!quotedText(in, name, length) || length > 10) return false;
      memcpy(data, name, length);
      memset(data + length, ' ', 10 - length);
      prefix = 10;
    }
    size_t size;
    if (!numericParameters(in, data + prefix, 0, command == Mt32Partial ? 58 : 4, size))
      return false;
    if (!size && !prefix) return true;
    const unsigned timbre = 0x080000 + (first - 1) * 0x200;
    unsigned address = timbre;
    if (command == Mt32Partial) address += rolandOffset(14 + (second - 1) * 58);
    if (command == Mt32Drum) {
      address = 0x030110 + (first - 24) * 4;
      if (address & 128) address = (address & ~128u) + 0x100;
    }
    rolandPacket(out, mt32Device, 0x16, address, data, prefix + size);
    return true;
  }

  bool u220Parameters(Input& in, DeviceCommand command, Output& out, int first) {
    if (!openParameters(in)) return false;
    uint8_t payload[64], data[26];
    Output fields(payload, sizeof(payload));
    const auto byte = [&fields](unsigned value) {
      fields.bytes({value & 15, (value >> 4) & 15});
    };
    const auto word = [&byte](unsigned value) {
      byte(value);
      byte(value >> 8);
    };
    size_t count;
    unsigned address;
    if (command == U220Timbre) {
      const uint8_t* name;
      size_t length;
      if (!quotedText(in, name, length) || length > 12 ||
          !numericParameters(in, data, 26, 26, count) || !inRange(data[1], 1, 128))
        return false;
      for (size_t i = 0; i < 12; ++i) byte(i < length ? name[i] : ' ');
      address = 0x020000 + rolandOffset((first - 1) * 64);
      word((data[1] - 1) | (data[0] << 7) | (data[17] << 12));
      byte(data[3] | (data[4] << 4));
      byte(data[2]);
      byte(data[5] | (data[6] << 4));
      byte(data[7] | (data[8] << 4));
      byte(data[10]);
      byte(data[9]);
      word(data[11] | (data[12] << 5) | (data[15] << 9));
      word(data[14] | (data[13] << 5) | (data[16] << 10));
      byte(data[23] << 4);
      byte(data[21] | (data[20] << 4));
      byte(data[18]);
      byte(data[19]);
      byte(data[22]);
      byte(data[24] | (data[25] << 4));
      word(0);
    } else {
      const size_t min = command == U220Setup ? 2 : command == U220Common ? 18 :
                         command == U220Part ? 13 : command == U220Drum ? 7 : 2;
      const size_t max = command == U220Setup ? 7 : command == U220DrumInst ? 20 : min;
      if (!numericParameters(in, data, min, max, count)) return false;
      switch (command) {
        case U220Setup:
          address = 0;
          fields.bytes({14, 7, 10, static_cast<unsigned>((data[0] << 1) | data[1])});
          if (count > 2) {
            fields.bytes({0, 0, 0, 0});
            byte(midiChannel(data[2]));
          }
          if (count > 3) {
            fields.bytes({0, 0});
            for (size_t i = 3; i < count; ++i) fields.put(data[i]);
          }
          break;
        case U220Common:
          address = 0x000618;
          word(data[4] | (data[2] << 6) | (data[5] << 11));
          word(data[8] | (data[6] << 7) | (data[0] << 13));
          word(data[3] | (data[10] << 11));
          word(data[9] | (data[11] << 6) | (data[7] << 12) | ((data[1] & 1) << 15));
          for (size_t i = 12; i < 18; i += 2) word(data[i] | (data[i + 1] << 8));
          break;
        case U220Drum:
          address = 0x000634;
          byte(data[1] | (data[0] << 5));
          byte(midiChannel(data[2]) | (data[6] << 5) | (data[5] << 6));
          byte(data[3] | (data[4] << 7));
          byte(0);
          break;
        case U220Part:
          if (!inRange(data[0], 1, 128)) return false;
          address = 0x000600 + rolandOffset(60 + (first - 1) * 16);
          byte((data[0] - 1) | (data[10] << 7));
          byte(data[1] | (data[7] << 5));
          word(midiChannel(data[2]) | (data[8] << 5) | (data[9] << 12));
          byte(data[3] | (data[12] << 7));
          byte(data[4] | (data[11] << 7));
          byte(data[5]);
          byte(data[6]);
          break;
        case U220DrumInst:
          if (!inRange(data[1], 1, 128)) return false;
          address = 0x110000 + (first << 8);
          --data[1];
          for (size_t i = 0; i < count; ++i) fields.put(data[i]);
          break;
        default: return false;
      }
    }
    if (fields.full) return false;
    rolandPacket(out, u220Device, 0x2b, address, payload, fields.pos);
    return true;
  }

  bool m1Directive(Input& in, bool emit, DeviceCommand command) {
    if (command != M1Print && !deviceId(in, emit, m1Device)) return false;
    if (command == M1Send) {
      if (!emit) return true;
      uint8_t data[127];
      Output payload(data, sizeof(data));
      m1Song[16] = 4;
      m1Song[17] = 120;
      m1Song[19] = 20;
      m1Song[30] = 0;
      memcpy(m1Song + 31, m1Effects, sizeof(m1Effects));
      const unsigned id = m1Device;
      payload.bytes({0xf0, 0x42, id, 0x19, 0x48, 0, 0, 0});
      for (size_t start = 0; start < sizeof(m1Song); start += 7) {
        unsigned high = 0;
        size_t end = start + 7;
        if (end > sizeof(m1Song)) end = sizeof(m1Song);
        for (size_t i = start; i < end; ++i) high |= (m1Song[i] >> 7) << (i - start);
        payload.put(high);
        for (size_t i = start; i < end; ++i) payload.put(m1Song[i] & 127);
      }
      payload.bytes({0xf7, 0xf0, 0x42, id, 0x19, 0x4e, 6, 0, 0xf7});
      return emitMidi(payload, true);
    }
    if (command == M1Print) {
      const uint8_t* name;
      size_t size;
      if (!quotedText(in, name, size) || size > 10) return false;
      if (emit && size) {
        memcpy(m1Song + 20, name, size);
        memset(m1Song + 20 + size, ' ', 10 - size);
      }
      return true;
    }
    uint8_t data[40];
    const size_t limit = command == M1Channels ? 8 : command == M1Part ? 40 : sizeof(m1Effects);
    size_t size;
    if (!openParameters(in) || !numericParameters(in, data, limit, limit, size)) return false;
    if (emit) {
      if (command == M1Channels) {
        for (size_t i = 0; i < 8; ++i) {
          const unsigned channel = midiChannel(data[i]);
          m1Song[i] = channel == 16 ? 0 : channel;
          m1Song[i + 8] = channel == 16 ? 0 : 3;
        }
      } else if (command == M1Part) {
        memcpy(m1Song + 56, data, size);
      } else {
        memcpy(m1Effects, data, size);
      }
    }
    return true;
  }

  bool deviceDirective(Input& in, bool emit, DeviceCommand command) {
    if (command >= M1Channels) return m1Directive(in, emit, command);
    in.spaces();
    int first = 0, second = 0;
    switch (command) {
      case Sc55Part: case Sc55Drum: case Mt32Drum: case Mt32Common: case Mt32Partial:
      case U220Part: case U220Timbre: case U220DrumInst:
        first = in.number();
        if (first == kMissing) return false;
        break;
      default: break;
    }
    if (command == Sc55Drum || command == Mt32Partial) {
      in.separators();
      second = in.number();
    }
    if ((command == Sc55Part && !inRange(first, 1, 16)) ||
        (command == Sc55Drum && (!inRange(first, 0, 1) || !inRange(second, 0, 127))) ||
        (command == Mt32Drum && !inRange(first, 24, 87)) ||
        ((command == Mt32Common || command == Mt32Partial) && !inRange(first, 1, 64)) ||
        (command == Mt32Partial && !inRange(second, 1, 4)) ||
        (command == U220Part && !inRange(first, 1, 6)) ||
        (command == U220Timbre && !inRange(first, 1, 128)) ||
        (command == U220DrumInst && !inRange(first, 35, 99))) return false;
    int& id = command < Mt32Drum ? sc55Device : command < U220Setup ? mt32Device : u220Device;
    if (!deviceId(in, emit, id)) return false;
    uint8_t data[240];
    Output payload(data, sizeof(data));
    if (command == Sc55Print || command == Mt32Print || command == U220Print) {
      in.separators();
      if (in.consume('=')) in.separators();
      const bool braced = command == U220Print && in.consume('{');
      const uint8_t* name;
      size_t size;
      if (!quotedText(in, name, size) || size > (command == Sc55Print ? 32u :
                                                command == Mt32Print ? 20u : 12u))
        return false;
      if (braced) {
        in.separators();
        if (!in.consume('}')) return false;
      }
      if (!size) return true;
      if (command == U220Print) {
        uint8_t packed[24];
        for (size_t i = 0; i < 12; ++i) {
          const unsigned byte = i < size ? name[i] : ' ';
          packed[2 * i] = byte & 15;
          packed[2 * i + 1] = byte >> 4;
        }
        rolandPacket(payload, id, 0x2b, 0x000600, packed, sizeof(packed));
      } else {
        rolandPacket(payload, id, command == Sc55Print ? 0x45 : 0x16,
                     command == Sc55Print ? 0x100000 : 0x200000, name, size);
      }
    } else if (command < Mt32Drum) {
      if (!sc55Parameters(in, command, payload, first, second)) return false;
    } else if (command < U220Setup) {
      if (!mt32Parameters(in, command, payload, first, second)) return false;
    } else {
      if (!u220Parameters(in, command, payload, first)) return false;
    }
    return emitMidi(payload, emit);
  }

  bool rolandSetup(Input& in, bool emit, RolandSetup type) {
    const bool mt32 = type >= Mt32Init;
    int& savedDevice = type == Exclusive ? rolandDevice : mt32 ? mt32Device : sc55Device;
    const int patch = type == Mt32Patch ? in.number() : 1;
    if (!inRange(patch, 1, 128)) return false;
    in.separators();
    const int requested = in.number();
    if (requested != kMissing && !inRange(requested, 0, 127)) return false;
    if (emit && requested != kMissing) savedDevice = requested;
    int model = mt32 ? 0x16 : 0x42;
    if (type == Exclusive) {
      in.separators();
      const int requestedModel = in.number();
      if (requestedModel != kMissing && !inRange(requestedModel, 0, 127)) return false;
      if (emit && requestedModel != kMissing) rolandModel = requestedModel;
      model = rolandModel;
    }
    const size_t lengthOffset = writer.pos + 1;
    unsigned count = 0, sum = 0;
    if (emit) writer.bytes({0x18, 0, 0, 0xf0, 0x41, static_cast<unsigned>(savedDevice),
                            static_cast<unsigned>(model), 0x12});
    const auto put = [&](unsigned value) {
      ++count;
      sum += value;
      if (emit) writer.put(value);
    };
    if (type == Sc55Init || type == Mt32Init) {
      if (type == Sc55Init) { put(0x40); put(0); put(0x7f); }
      else { put(0x7f); put(0); put(0); }
      put(0);
    } else {
      if (!openParameters(in)) return false;
      switch (type) {
        case Sc55Reserve: put(0x40); put(1); put(0x10); break;
        case Sc55Reverb: put(0x40); put(1); put(0x30); break;
        case Sc55Chorus: put(0x40); put(1); put(0x38); break;
        case Mt32Patch: put(5); put((patch - 1) / 16); put(((patch - 1) % 16) * 8); break;
        case Mt32Reserve: put(0x10); put(0); put(4); break;
        case Mt32Reverb: put(0x10); put(0); put(1); break;
        case Mt32PartSetup: put(0x10); put(0); put(0x0d); break;
        default: break;
      }
      unsigned values[16] = {};
      unsigned size = 0;
      in.separators();
      while (!in.consume('}')) {
        const int quote = in.peek();
        if (type == Exclusive && (quote == '\'' || quote == '"')) {
          ++in.p;
          while (!in.done() && in.peek() != quote) put(*in.p++);
          if (!in.consume(quote)) return false;
        } else {
          const int value = in.number();
          if (!inRange(value, 0, type == Exclusive ? 16383 : 127)) return false;
          if (type == Sc55Reserve) {
            if (size >= 16) return false;
            values[size] = value;
          } else {
            if (value > 127) put(value >> 7);
            if (type == Mt32PartSetup) put(inRange(value, 1, 16) ? value - 1 : 16);
            else put(value & 127);
          }
        }
        ++size;
        in.separators();
      }
      if (type == Sc55Reserve) {
        // sc55_p_rsv は短い指定でもパート10を先頭に16バイト送る。
        if (!size) {
          if (emit && !writer.full) writer.pos = lengthOffset - 1;
          return !writer.full;
        }
        put(values[9]);
        for (unsigned i = 0; i < 16; ++i) if (i != 9) put(values[i]);
      }
    }
    // 原版の .ROLAND_EXCLUSIVE は空のデータを送らず、アドレス3バイトだけの指定も送る。
    if (type == Exclusive && count == 0) {
      if (emit && !writer.full) writer.pos = lengthOffset - 1;
      return !writer.full;
    }
    if ((type != Exclusive && count < 4) || count > 65528) return false;
    if (emit) {
      writer.patchWord(lengthOffset, count + 7);
      writer.bytes({(0u - sum) & 127, 0xf7});
      hasSetup = true;
      hasMidiSetup = true;
    }
    return !writer.full;
  }

  int sampleKey(Input& args) const {
    const int octave = args.number();
    args.spaces();
    const int letter = upper(args.peek());
    if (!inRange(octave, -1, 9) || !inRange(letter, 'A', 'G')) return kMissing;
    ++args.p;
    int key = (octave + 1) * 12 + kSemitones[letter - 'A'];
    for (args.spaces(); args.peek() == '#' || args.peek() == '+' || args.peek() == '-';
         args.spaces()) {
      key += *args.p++ == '-' ? -1 : 1;
    }
    return inRange(key, 0, 127) ? sampleBank + key : kMissing;
  }

  bool sampleFile(Input& args, bool emit, int key) {
    if (!inRange(key, 0, ZMUSIC_ZPD_SAMPLES - 1)) return false;
    while (args.consume('=') || args.consume(',') || args.consume(':')) args.spaces();
    int sourceKey = args.number();
    if (args.consume('.') || args.consume('#')) {
      if (!args.consume('O')) return false;
      sourceKey = sampleKey(args);
      if (sourceKey == kMissing) return false;
    }
    if (sourceKey != kMissing && !inRange(sourceKey, 0, ZMUSIC_ZPD_SAMPLES - 1)) return false;
    const uint8_t* name = args.p;
    const uint8_t* end = name;
    if (sourceKey == kMissing) {
      const bool quoted = args.consume('"');
      name = args.p;
      while (!args.done() && (quoted ? args.peek() != '"' : args.peek() > ' ' && args.peek() != ','))
        ++args.p;
      end = args.p;
      if (name == end || (quoted && !args.consume('"'))) return false;
    }

    unsigned pitch = 0, volume = 0, mix = 0xffff, delay = 0, cut = 0, size = 0;
    unsigned reverse = 0, fadeOffset = 0, fadeMode = 0, fadeLevel = 0;
    bool pitchSpecified = false;
    for (args.separators(); !args.done(); args.separators()) {
      const int command = upper(*args.p++);
      if (command == 'R') {
        reverse = 255;
        continue;
      }
      args.spaces();
      const int n = command == 'M' && args.consume('O') ? sampleKey(args) : args.number();
      if (command != 'F' && !inRange(n, command == 'P' ? -12 : 0, 65535)) return false;
      switch (command) {
        case 'P':
          if (!inRange(n, -12, 12)) return false;
          pitch = n + 12;
          pitchSpecified = true;
          if (!volume) volume = 100;
          break;
        case 'V':
          if (!inRange(n, 1, 300)) return false;
          volume = n;
          if (!pitchSpecified) pitch = 12;
          break;
        case 'M': {
          if (n >= ZMUSIC_ZPD_SAMPLES) return false;
          mix = n;
          args.separators();
          const int mixDelay = args.number();
          if (mixDelay != kMissing) {
            if (mixDelay < 0) return false;
            delay = mixDelay;
          }
          break;
        }
        case 'D': delay = n; break;
        case 'C': {
          cut = n;
          args.separators();
          const int cutSize = args.number();
          if (cutSize != kMissing && cutSize < 0) return false;
          size = cutSize == kMissing ? 0 : cutSize;
          if (!cut && !size) return false;
          break;
        }
        case 'F': {
          const int offset = n == kMissing ? 0 : n;
          fadeOffset = offset < 0 ? -offset : offset;
          fadeMode = offset < 0 ? 255 : 1;
          args.separators();
          const int level = args.number();
          if (level != kMissing && !inRange(level, 0, 127)) return false;
          fadeLevel = level == kMissing ? 0 : level;
          break;
        }
        default: return false;
      }
    }
    if (emit) {
      hasSetup = true;
      writer.put(0x40);
      writer.word(key);
      writer.word(pitch);
      writer.word(volume);
      writer.word(delay);
      writer.word(mix);
      writer.word(cut);
      writer.word(size);
      writer.put(reverse);
      writer.word(fadeOffset);
      writer.bytes({fadeMode, fadeLevel});
      if (sourceKey != kMissing) {
        writer.word(0);
        writer.word(sourceKey);
      } else {
        for (; name < end; ++name) writer.put(*name);
        writer.put(0);
      }
    }
    return true;
  }

  bool waveform(Input& in, bool emit) {
    const int number = in.number();
    in.separators();
    const int mode = in.number();
    in.separators();
    const int loop = in.number();
    in.spaces();
    if (in.consume('=')) in.spaces();
    if (!inRange(number, 8, 31) || !inRange(mode, 0, 2) || !in.consume('{')) return false;
    const size_t countOffset = writer.pos + 1;
    if (emit) {
      writer.bytes({0x4a, 0, 0, static_cast<unsigned>(number), static_cast<unsigned>(mode)});
      writer.word(loop == kMissing ? 0 : loop);
    }
    unsigned count = 0;
    in.separators();
    while (!in.consume('}')) {
      const bool rawWord = in.peek() == '$' || in.peek() == '%';
      const int sample = in.number();
      if (!inRange(sample, -32768, rawWord ? 65535 : 32767) || ++count > 65535) return false;
      if (emit) writer.word(sample);
      in.separators();
    }
    if (count == 0 || (loop != kMissing && !inRange(loop, 0, count))) return false;
    if (emit) writer.patchWord(countOffset, count);
    return !writer.full;
  }

  bool atLineStart(const uint8_t* position) const {
    while (position != source.p) {
      const int previous = *--position;
      if (previous == '\n' || previous == '\r') return true;
      if (previous > ' ') return false;
    }
    return true;
  }

  bool voice(Input& args, int kind, bool braced, bool emit) {
    const int index = args.number();
    if (!inRange(index, 1, 200)) return false;
    args.separators();
    if (braced) {
      if (args.consume('=')) args.spaces();
      if (!args.consume('{')) return false;
    }
    if (kind == 'V' && args.number() != 0) return false;
    uint8_t params[55] = {};
    if (kind == '@') {
      params[46] = 15;
      params[47] = 3;
    }
    unsigned count = 0;
    args.separators();
    const int closing = braced ? '}' : ')';
    while (!args.done() && args.peek() != closing && count < sizeof(params)) {
      if (args.peek() == '*') {
        args.line();
        args.separators();
        continue;
      }
      const int value = args.number();
      if (!inRange(value, -128, 255)) return false;
      params[count++] = value;
      args.separators();
    }
    // t_vset は55個のパラメーターを読み終えた時点でも音色を確定する。
    if (count < (kind == '@' ? 46u : 55u)) return false;
    if (!args.consume(closing) && (count < sizeof(params) || braced || digit(args.peek()))) return false;
    if (!emit) return true;
    hasVoices = true;
    writer.bytes({kind == '@' ? 0x1bu : 0x04u, static_cast<unsigned>(index)});
    for (uint8_t value : params) writer.put(value);
    return true;
  }

  bool assign(Input args, bool midiBase, int& nextAdpcm, int& track, int& ch) {
    args.spaces();
    // 原版の get_str_ch はチャンネル名と番号の間のハイフンを区切りとして扱う。
    if (args.word("FM")) {
      args.spaces();
      args.consume('-');
      const int number = args.number();
      if (!inRange(number, 1, 8)) return false;
      ch = number - 1;
    } else if (args.word("ADPCM") || args.word("PCM")) {
      args.spaces();
      const bool hyphen = args.consume('-');
      const int number = args.number();
      if (number == kMissing ? hyphen : !inRange(number, 0, 8)) return false;
      ch = number <= 0 ? kAdpcmChannel : pcm8Channel(number);
    } else {
      const bool midi = args.word("MIDI");
      if (midi) {
        args.spaces();
        args.consume('-');
      }
      const int number = args.number();
      if (!inRange(number, 1, midi ? 16 : 32)) return false;
      if (midi) ch = number + 8;
      else ch = channelNumber(number, midiBase);
    }
    args.separators();
    track = args.number();
    args.spaces();
    if (!inRange(track, 1, kTrackCount) || !args.done()) return false;
    // 原版の無番号アサインは PCM8 チャンネルを順に消費する。
    if (ch == kPcm8FirstChannel) nextAdpcm = 2;
    if (ch == kAdpcmChannel && nextAdpcm <= 8) {
      ch = pcm8Channel(nextAdpcm++);
    }
    --track;
    return true;
  }

  bool common(Input args, int type) {
    // 演奏時・開発時の操作は ZMD2 の演奏データには含めない。
    if (strchr("CEFIMPQRS", type)) {
      if (type == 'S') hasSetup = true;
      return true;
    }
    if (type == 'X') return commonMidiData(args, false, true) && args.done();
    int value = args.number(false, type == 'O' || type == 'B' ? INT32_MAX : UINT16_MAX);
    args.spaces();
    if (!args.done()) return false;
    if (type == 'B') {
      midiChannelBase = value != kMissing && value != 0;
      return true;
    }
    if (type == 'D' || type == 'U') return true;
    if (type == 'O' && value >= 0) {
      writer.put(5);
      writer.word(value < ZMUSIC_MIN_TEMPO ? ZMUSIC_MIN_TEMPO :
                  value > ZMUSIC_MAX_TEMPO ? ZMUSIC_MAX_TEMPO : value);
      return true;
    }
    if (type == 'Z') {
      if (value == kMissing) value = kWholeNoteTicks;
      if (!inRange(value, 1, 254)) return false;
      const uint32_t base = 15000000u / value;
      writer.bytes({0x42, static_cast<unsigned>(value)});
      writer.word(base >> 16);
      writer.word(base);
      return true;
    }
    return false;
  }

  bool readMmlLine(Input& in, int trackId, Track& track, const bool* selected) {
    const uint8_t* start = in.p;
    in.line();
    Input mml = {start, in.p};
    mml.spaces();
    // mml_conv は改行やコメントで共通コマンドの読み取り側に戻る。
    if (mml.done() || mml.peek() >= 128) return true;
    if (trackId < 0) {
      for (int i = 0; i < kTrackCount; ++i) hasMml[i] |= selected[i];
    } else if (selected[trackId]) {
      track.fmMasterVolume = fmMasterVolume;
      for (; !mml.done() && mml.peek() < 128; mml.spaces()) {
        const uint8_t* token = mml.p;
        if (!track.token(mml)) return fail(token, "invalid or unsupported MML command");
        if (writer.full) return fail(token, "ZMD2 output exceeds capacity");
      }
    }
    return true;
  }

  bool scan(int trackId) {
    const bool commonPass = trackId < 0;
    fmMasterVolume = 255;
    sampleBank = 0;
    bool selected[kTrackCount] = {};
    Track track(writer, kWholeNoteTicks, -1, trackNumbers);
    int nextAdpcm = 1;
    Input in = source;
    for (in.spaces(); !in.done(); in.spaces()) {
      const uint8_t* start = in.p;
      Input numeric = in;
      const int sample = atLineStart(start) && (digit(in.peek()) || in.peek() == '$' ||
                                                 in.peek() == '%') ? numeric.number(true) : kMissing;
      numeric.spaces(true);
      if (in.peek() >= 128 || (in.peek() == '*' && atLineStart(start))) {
        in.line();
      } else if (sample != kMissing && numeric.consume('=')) {
        in.line();
        Input args = {numeric.p, in.p};
        if (!sampleFile(args, commonPass, sample)) return fail(start, "invalid ADPCM definition");
      } else if ((in.peek() == '.' || in.peek() == '#') && atLineStart(start)) {
        ++in.p;
        if (!directive(in, commonPass)) return fail(start, "unsupported ZMS directive");
      } else if (const int type = controlType(in)) {
        ++in.p;
        in.spaces();
        ++in.p;
        if (type == 'V' || type == '@') {
          if (!voice(in, type, false, commonPass)) return fail(start, "invalid FM voice");
          continue;
        }
        if (type == 'P') {
          // 原版の t_play は引数を読む前に改行や EOF に達しても全トラックを再生する。
          Input tail = in;
          tail.spaces();
          if (tail.done()) break;
        }
        const uint8_t* argsStart = in.p;
        while (!in.done() && in.peek() != ')') {
          if (in.peek() == '/') in.line();
          else ++in.p;
        }
        if (!in.consume(')')) return fail(start, "unterminated ZMS command");
        Input args = {argsStart, in.p - 1};
        if (type == 'A') {
          int assignedTrack, assignedChannel;
          if (!assign(args, commonPass ? midiChannelBase : track.midiChannelBase,
                      nextAdpcm, assignedTrack, assignedChannel))
            return fail(start, "invalid channel assignment");
          if (commonPass) {
            if (channel[assignedTrack] < 0) assignmentOrder[assignmentCount++] = assignedTrack;
            channel[assignedTrack] = assignedChannel;
          } else if (trackId == assignedTrack) {
            track.adpcm = isAdpcm(assignedChannel);
            track.midi = isMidi(assignedChannel);
          }
        } else if (type == 'T') {
          for (bool& active : selected) active = false;
          do {
            const int number = args.number();
            if (!inRange(number, 1, kTrackCount)) return fail(start, "invalid track number");
            selected[number - 1] = true;
            args.separators();
          } while (!args.done());
          // 原版の t_trk はトラック指定に続く同じ行の入力を mml_conv に渡す。
          if (!readMmlLine(in, trackId, track, selected)) return false;
        } else if (commonPass) {
          if (!common(args, type)) return fail(start, "invalid ZMS command");
        } else if (type == 'B' || type == 'D' || type == 'U' || type == 'Z') {
          const int value = args.number(false, type == 'B' ? INT32_MAX : UINT16_MAX);
          if (type == 'B') track.midiChannelBase = value != kMissing && value != 0;
          if (type == 'D') track.debugMarkers = value == kMissing ? !track.debugMarkers : value != 0;
          if (type == 'U') track.relativeVolumeIsVelocity = value != kMissing && value != 0;
          if (type == 'Z') track.whole = value == kMissing ? kWholeNoteTicks : value;
        }
      } else if (!readMmlLine(in, trackId, track, selected)) {
        return false;
      }
      if (writer.full) return fail(start, "ZMD2 output exceeds capacity");
    }
    // 原版では :| がない分岐のオフセットを 0 のまま残す。
    return true;
  }

  bool compile() {
    writer.bytes({0x10, 'Z', 'm', 'u', 'S', 'i', 'C', 0x20});
    if (!scan(-1)) return false;
    unsigned count = 0;
    bool hasTrackData = false;
    bool hasAssignedMml = false;
    for (int i = 0; i < kTrackCount; ++i) {
      hasTrackData |= hasMml[i];
      hasAssignedMml |= hasMml[i] && channel[i] >= 0;
      trackNumbers[i] = 0xff;
    }
    for (unsigned index = 0; index < assignmentCount; ++index) {
      const int track = assignmentOrder[index];
      if (hasMml[track]) trackNumbers[track] = count++;
    }
    unassignedMml = hasTrackData && !hasAssignedMml;
    // 音色定義専用や未割り当ての ZMS は、トラック数0でも共通データを開ける。
    if (!count && !unassignedMml && !hasMidiSetup && (hasTrackData || (!hasVoices && !hasSetup)))
      return fail(source.p, "no ZMS tracks or setup commands");
    writer.put(0xff);
    if (writer.pos & 1) writer.put(0xff);
    writer.word(count);
    size_t entry = writer.pos;
    for (unsigned i = 0; i < count * 6; ++i) writer.put(0);
    if (writer.full) return fail(source.p, "ZMD2 output exceeds capacity");
    // (T...) が同じトラックを何度も選べるため、トラックごとに走査して連続領域へ出力。
    for (unsigned index = 0; index < assignmentCount; ++index) {
      const int i = assignmentOrder[index];
      if (!hasMml[i]) continue;
      const size_t offset = writer.pos - (entry + 4);
      writer.patchWord(entry, offset >> 16);
      writer.patchWord(entry + 2, offset);
      writer.patchWord(entry + 4, channel[i]);
      if (!scan(i)) return false;
      writer.put(0xff);
      if (writer.full) return fail(source.p, "ZMD2 output exceeds capacity");
      entry += 6;
    }
    return true;
  }
};
}  // namespace

size_t compileZms(const uint8_t* source, size_t length, uint8_t* dest, size_t capacity,
                  unsigned& errorLine, const char*& error, bool* unassignedMml) {
  if (unassignedMml) *unassignedMml = false;
  errorLine = 1;
  error = "empty ZMS source";
  if (!source || !length) return 0;
  Compiler compiler({source, source + length}, dest, capacity);
  if (compiler.compile()) {
    if (unassignedMml) *unassignedMml = compiler.unassignedMml;
    error = nullptr;
    return compiler.writer.pos;
  }
  for (const uint8_t* p = source; p < compiler.errorAt; ++p) {
    if (*p == '\n' || (*p == '\r' && (p + 1 == compiler.errorAt || p[1] != '\n'))) ++errorLine;
  }
  error = compiler.error;
  return 0;
}
