#include "zmusic.h"

#include <initializer_list>
#include <string.h>

// Z-MUSIC SYSTEM v2.08 MML compiler. Copyright (C) 1991-1994 Zenji Nishikawa.
// Reference: reference/zmusic2/unified/mml_compile.s.
namespace {
constexpr int kTrackCount = 80;
constexpr int kWholeNoteTicks = 192;
constexpr int kMissing = -65536;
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
    while (p != end && *p != '\n' && *p != '\r' && *p != 0x1a) ++p;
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
  int number(bool sameLine = false) {
    spaces(sameLine);
    Input next = *this;
    const bool negative = next.consume('-');
    if (!negative) next.consume('+');
    const int radix = next.consume('$') ? 16 : next.consume('%') ? 2 : 10;
    int value = 0;
    bool found = false;
    while (!next.done()) {
      const int c = upper(next.peek());
      const int n = digit(c) ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 16;
      if (n >= radix) break;
      if (value > (65535 - n) / radix) return kMissing;
      value = value * radix + n;
      ++next.p;
      found = true;
    }
    if (!found) return kMissing;
    *this = next;
    return negative ? -value : value;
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
  int volumeLevel = 127;
  int relativeVolume = 1;
  int relativeVelocity = 1;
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

  Track(Output& dest, int wholeTicks, bool isAdpcmTrack, const uint8_t* numbers)
      : out(&dest), whole(wholeTicks), adpcm(isAdpcmTrack), trackNumbers(numbers),
        length(wholeTicks / 4) {}

  int duration(Input& in, int defaultTicks) {
    in.spaces(true);
    const bool absolute = in.consume('*');
    const int value = in.number(true);
    if (value == kMissing && (absolute || digit(in.peek()) || in.peek() == '$')) return 0;
    if (value != kMissing && !inRange(value, 1, absolute ? 65534 : whole)) return 0;
    const int ticks = value == kMissing ? defaultTicks : absolute ? value : whole / value;
    return durationSuffix(in, ticks, defaultTicks);
  }

  int durationSuffix(Input& in, int ticks, int defaultTicks) {
    int fraction = ticks;
    // 原版と同じく改行前までを音長として扱う。
    in.spaces(true);
    for (;;) {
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
          return 0;
      } else {
        break;
      }
      ticks += fraction;
      if (ticks > 65534) return 0;
      in.spaces(true);
    }
    return ticks <= 65534 ? ticks : 0;
  }

  int pitch(Input& in, int letter) const {
    int accidental = in.consume('!') ? 0 : keySignature[letter - 'A'];
    for (;;) {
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
      if (!modifiers.gate) return false;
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
    int level = velocityCount ? velocities[velocityCount - 1] : volumeLevel;
    velocityCount = velocityIndex = 0;
    do {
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
    } while (in.consume(','));
    if (!velocityCount) return false;
    velocityEnabled = velocityCount > 1;
    if (!velocityEnabled) {
      volumeLevel = level;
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
    if (!inTuplet && !wait) {
      Input immediate = in;
      immediate.spaces(true);
      if (immediate.consume('*') && immediate.number(true) == 0) {
        immediate.spaces();
        const bool tied = immediate.consume('&');
        if (rest) restoreVelocity();
        else applyVelocity();
        out->bytes({tied ? 0xcdu : 0xadu, static_cast<unsigned>(code)});
        in = immediate;
        lastGate = 0;
        return !out->full;
      }
    }
    int ticks;
    if (inTuplet) {
      ticks = nextTupletStep();
    } else {
      ticks = duration(in, length);
    }
    NoteModifiers modifiers;
    if (!ticks || (!wait && !readNoteModifiers(in, modifiers))) return false;
    const int on = wait ? 0 : modifiers.gate ? modifiers.gate : defaultGate(ticks);
    applyNoteVelocity(modifiers, rest);
    wideGate = ticks > 254 || on > 254;
    if (wideGate) {
      out->bytes({0xfe, static_cast<unsigned>(code)});
      out->word(ticks);
      lastGate = out->pos;
      out->word(on);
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
      if (!ticks) return false;
      modifiers.gate = 0;
      explicitLength = specified;
    }
    return readNoteModifiers(in, modifiers);
  }

  bool portamento(Input& in) {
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
    in.spaces();
    // 括弧内は音符と同じ音長表記。括弧の後ろは * の有無にかかわらず絶対tick数。
    const bool hasStepPrefix = in.consume('*');
    const int explicitStep = in.number();
    if ((hasStepPrefix && explicitStep == kMissing) || (inTuplet && explicitStep != kMissing))
      return false;
    const int originalStep = explicitStep == kMissing ? innerLength : explicitStep;
    if (in.consume(',')) {
      in.spaces();
      in.consume('*');
      portamentoDelay = in.number();
    }
    if (!inRange(originalStep, 1, 32767) || !inRange(portamentoDelay, 0, originalStep - 1))
      return false;
    int step = originalStep;
    int delta = (target - source) * 64;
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
    const int gateTicks = inTuplet ? (originalStep == 1 ? 0xffff : defaultGate(slideTicks))
                                   : modifiers.gate ? modifiers.gate : gate(in, step);
    out->word(gateTicks);
    out->word(portamentoDelay);
    out->word(delta / slideTicks);
    out->bytes({static_cast<unsigned>(fraction), delta < 0 ? 0xffu : 1u});
    return !out->full;
  }

  bool chord(Input& in) {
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
    in.spaces();
    if (inTuplet) {
      step = nextTupletStep();
    } else {
      const bool hasStepPrefix = in.consume('*');
      const int absolute = in.number();
      if (hasStepPrefix && absolute == kMissing) return false;
      if (absolute != kMissing) step = absolute;
    }
    if (in.consume(',')) chordDelay = in.number();
    if (!inRange(step, 1, 65534) || !inRange(chordDelay, 0, 255) ||
        static_cast<int>(count - 1) * chordDelay >= step) return false;
    applyNoteVelocity(modifiers);
    out->put(0xe2);
    out->word(step);
    lastGate = out->pos;
    wideGate = true;
    out->word(modifiers.gate ? modifiers.gate : gate(in, step));
    out->put(chordDelay);
    for (unsigned key : keys) out->put(key);
    return !out->full;
  }

  bool repeat(Input& in, int c) {
    if (inTuplet) return false;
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
        return iteration == kMissing || inRange(iteration, 1, 255);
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
      if (!skipLast && !inRange(iteration, 1, 255)) return false;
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
    in.spaces();
    if (in.consume('!') || in.consume('@') || in.word("END")) {
      // デバッグ用マーカー。原版の通常コンパイルでもデータを出力しない。
      in.spaces();
      return in.consume(']');
    }
    int command = 0;
    if (in.word("DO")) {
      command = 9;
    } else if (in.word("LOOP")) {
      command = 10;
    } else if (in.word("D.C.")) {
      command = 3;
    } else if (in.word("SEGNO") || in.consume('$')) {
      command = 4;
    } else if (in.word("D.S.")) {
      command = 5;
    } else if (in.word("CODA")) {
      command = 6;
    } else if (in.word("TOCODA") || in.consume('*')) {
      command = 7;
    } else if (in.word("FINE") || in.consume('^')) {
      command = 8;
    } else if (in.word("K.SIGN")) {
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
    if (command) out->bytes({0xc0, static_cast<unsigned>(command)});
    return true;
  }

  bool directData(Input& in) {
    if (inTuplet) return false;
    do {
      const int value = in.number();
      if (!inRange(value, 0, 255)) return false;
      out->put(value);
      in.separators();
    } while (digit(in.peek()) || in.peek() == '$' || in.peek() == '%');
    lastGate = 0;
    return !out->full;
  }

  bool velocity(int n, int sign, bool extended) {
    const bool relative = sign == '+' || sign == '-';
    if (relative && (!inRange(n, -127, 127) || n == 0)) return false;
    if (!relative && n != kMissing && !inRange(n, 0, 127)) return false;
    restoreVelocity();
    velocityEnabled = false;
    if (!extended && relative) {
      out->bytes({n > 0 ? 0xcau : 0xcbu, static_cast<unsigned>(n > 0 ? n : -n)});
      return true;
    }
    if (extended && relative) relativeVelocity = n;
    if (extended && (relative || n == kMissing)) {
      volumeLevel += relativeVelocity;
      if (volumeLevel < 0) volumeLevel = 0;
      if (volumeLevel > 127) volumeLevel = 127;
    } else if (n != kMissing) {
      volumeLevel = n;
    }
    out->bytes({0xb9, static_cast<unsigned>(volumeLevel)});
    return true;
  }

  bool aftertouch(Input& in) {
    in.spaces();
    if (!digit(in.peek()) && in.peek() != '+' && in.peek() != '-' &&
        in.peek() != '$' && in.peek() != '%' && in.peek() != ',') {
      out->bytes({0xbe, 0});
      return true;
    }
    int level = volumeLevel;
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

  bool detune(Input& in, int source, bool midiUnits) {
    in.spaces();
    const int target = in.consume(',') ? in.number() : kMissing;
    if (source == kMissing && target == kMissing) {
      out->bytes({0xbd, 0});
      return true;
    }
    const int min = midiUnits ? -8192 : -768;
    const int max = midiUnits ? 8191 : 768;
    if (!inRange(source, min, max)) return false;
    const int fmSource = midiUnits ? source * 64 / 683 : source;
    const int midiSource = midiUnits ? source : source * 683 / 64;
    if (target == kMissing) {
      out->put(0xd1);
      out->word(fmSource);
      out->word(midiSource);
      return true;
    }
    if (!inRange(target, min, max) || source == target) return false;
    in.spaces();
    if (in.consume(',')) {
      const int delay = in.number();
      if (!inRange(delay, 0, 32767)) return false;
      bendDelay = delay;
    }
    const int fmTarget = midiUnits ? target * 64 / 683 : target;
    const int midiTarget = midiUnits ? target : target * 683 / 64;
    out->put(0xe1);
    out->word(fmSource);
    out->word(fmTarget - fmSource);
    out->word(midiSource);
    out->word(midiTarget - midiSource);
    out->word(bendDelay);
    out->put(target > source ? 1 : 0xff);
    return true;
  }

  bool setting(Input& in, int c, bool extended) {
    static constexpr unsigned volume[] = {
        85, 87, 90, 93, 95, 98, 101, 103, 106, 109, 111, 114, 117, 119, 122, 125, 127};
    if (c == 'Z') return extended ? aftertouch(in) : velocitySequence(in);
    if (c == 'L') {
      if (inTuplet) return false;
      in.spaces();
      const bool absolute = !extended && in.consume('*');
      const int n = in.number();
      if (!inRange(n, 1, extended || absolute ? 65534 : whole)) return false;
      // 行頭のディレクティブを付点として読まない。
      Input lineEnd = in;
      lineEnd.line();
      Input suffix = {in.p, lineEnd.p};
      const int ticks = durationSuffix(suffix, extended || absolute ? n : whole / n, length);
      if (!ticks) return false;
      in.p = suffix.p;
      length = ticks;
      return true;
    }
    in.spaces();
    const int sign = in.peek();
    const int n = in.number();
    switch (c) {
      case '@':
      case 'I':
        if (extended) return false;
        if (!inRange(n, 1, adpcm ? 4 : 200)) return false;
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
        }
        in.spaces();
        // @Qn はキーオフを n tick 早める。第2引数で固定長モードを切り替える。
        if (in.consume(',')) {
          const int mode = in.number();
          if (mode == kMissing) return false;
          fixedGate = mode != 0;
        }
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
      case 'V':
        if (!inRange(n, 0, extended ? 127 : 16)) return false;
        restoreVelocity();
        if (extended) volumeLevel = n;
        else if (adpcm) volumeLevel = n ? n * 8 - 1 : 0;
        else volumeLevel = volume[n];
        if (!adpcm) volumeLevel = volumeLevel * fmMasterVolume / 255;
        out->bytes({0xb6, static_cast<unsigned>(127 - volumeLevel)});
        return true;
      case 'W':
      case 'J':
        if (extended) return false;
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
        if (!inRange(n, extended ? 0 : 20, extended ? 255 : 300)) return false;
        out->put(extended ? 0x90 : 0x91);
        out->word(n);
        return true;
      case 'R':
        if (!extended) return false;
        out->bytes({0xac, n == kMissing || n == 0 ? 0u : 255u});
        return true;
      case 'M':
        return extended && pitchModulation(in, n);
      case 'A':
        in.spaces();
        if (!extended || (n != kMissing && !inRange(n, -127, 127)) || in.peek() == ',')
          return false;
        if (n == kMissing || n == 0) out->bytes({0xbc, 0});
        else out->bytes({0xae, static_cast<uint8_t>(n)});
        return true;
      case 'C': {
        if (!extended) return false;
        in.spaces();
        const int reset = in.consume(',') ? in.number() : kMissing;
        in.spaces();
        const int initial = in.consume(',') ? in.number() : kMissing;
        if ((n == kMissing && reset == kMissing && initial == kMissing) ||
            (n != kMissing && !inRange(n, 0, 127)) ||
            (reset != kMissing && reset < 0) ||
            (initial != kMissing && !inRange(initial, 0, 127))) return false;
        const int resetValue = reset == kMissing ? 255 : (reset > 127 ? 128 : reset);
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
        if (adpcm || (n != kMissing && !inRange(n, 0, 31))) return false;
        velocityEnabled = n != kMissing && (n & 16) != 0 && velocityCount != 0;
        out->bytes({0xc7, n == kMissing ? 0u : static_cast<unsigned>(n)});
        return true;
      case 'N':
        if (!inRange(n, 1, 32) || (n > 8 && !isAdpcm(n - 1))) return false;
        adpcm = isAdpcm(n - 1);
        out->bytes({0xa3, static_cast<unsigned>(n - 1)});
        return true;
      case 'S':
      case 'H': {
        in.spaces();
        const int second = in.consume(',') ? in.number() : kMissing;
        if (n == kMissing && second == kMissing) return false;
        const int min = extended && c == 'S' ? 1 : 0;
        const int max = extended ? (c == 'S' ? 32767 : 65534) : (c == 'S' ? 31 : 65535);
        if ((n != kMissing && !inRange(n, min, max)) ||
            (second != kMissing && !inRange(second, min, max))) return false;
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
        const int change = adpcm ? relativeVolume : relativeVolume * fmMasterVolume / 255;
        volumeLevel += c == '~' ? change : -change;
        if (volumeLevel < 0) volumeLevel = 0;
        else if (volumeLevel > 127) volumeLevel = 127;
        out->bytes({c == '~' ? 0xaau : 0xabu, static_cast<unsigned>(change)});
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
    if (inTuplet) return false;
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
    if (!ticks) return false;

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
  enum RolandSetup { Exclusive, Sc55Init, Mt32Init, Sc55Reverb, Sc55Reserve, Mt32Patch };
  Input source;
  Output writer;
  int channel[kTrackCount];
  uint8_t trackNumbers[kTrackCount];
  bool hasMml[kTrackCount] = {};
  bool hasVoices = false;
  bool hasSetup = false;
  bool hasMidiSetup = false;
  int fmMasterVolume = 255;
  int sc55Device = 0x10;
  int mt32Device = 0x10;
  int rolandDevice = 0x10;
  int rolandModel = 0x16;
  bool unassignedMml = false;
  bool midiChannelBase = false;
  int whole = kWholeNoteTicks;
  int nextAdpcm = 1;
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
    if (c == 'B') {
      in.number();
      in.spaces();
      return in.peek() == ')' ? c : 0;  // (bc) などはポルタメント。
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
    return strchr("IMOPSTVZ@", c) ? c : 0;
  }

  bool directive(Input& in, bool emit) {
    if (in.word("WAVE_FORM")) return waveform(in, emit);
    if (in.word("FM_VSET")) return voice(in, '@', true, emit);
    if (in.word("ROLAND_EXCLUSIVE")) return rolandSetup(in, emit, Exclusive);
    if (in.word("SC55_INIT")) return rolandSetup(in, emit, Sc55Init);
    if (in.word("MT32_INIT")) return rolandSetup(in, emit, Mt32Init);
    if (in.word("SC55_REVERB")) return rolandSetup(in, emit, Sc55Reverb);
    if (in.word("SC55_V_RESERVE")) return rolandSetup(in, emit, Sc55Reserve);
    if (in.word("MT32_PATCH")) return rolandSetup(in, emit, Mt32Patch);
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
      if (emit) sampleBank = (bank - 1) * 128;
      return true;
    }
    if (args.consume('O')) return sampleFile(args, emit);
    const bool blockData = args.word("ADPCM_BLOCK_DATA");
    if (!blockData && !args.word("ADPCM_LIST")) return false;
    args.spaces();
    if (args.consume('=')) args.spaces();
    const bool quoted = args.consume('"');
    const uint8_t* name = args.p;
    while (!args.done() && (quoted ? args.peek() != '"' : args.peek() > ' ')) ++args.p;
    const uint8_t* end = args.p;
    if (name == end || (quoted && !args.consume('"'))) return false;
    if (emit) {
      hasSetup = true;
      writer.put(blockData ? 0x63 : 0x60);
      for (; name < end; ++name) writer.put(*name);
      writer.put(0);
    }
    return true;
  }

  bool rolandSetup(Input& in, bool emit, RolandSetup type) {
    const bool mt32 = type == Mt32Init || type == Mt32Patch;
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
      in.separators();
      if (in.consume('=')) in.spaces();
      if (!in.consume('{')) return false;
      if (type == Sc55Reverb || type == Sc55Reserve) {
        put(0x40); put(1); put(type == Sc55Reverb ? 0x30 : 0x10);
      }
      if (type == Mt32Patch) { put(5); put((patch - 1) / 16); put(((patch - 1) % 16) * 8); }
      unsigned values[16];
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
            put(value & 127);
          }
        }
        ++size;
        in.separators();
      }
      if (type == Sc55Reserve) {
        if (size != 16) return false;
        put(values[9]);
        for (unsigned i = 0; i < 16; ++i) if (i != 9) put(values[i]);
      }
    }
    if (count < 4 || count > 65528) return false;
    if (emit) {
      writer.patchWord(lengthOffset, count + 7);
      writer.bytes({(0u - sum) & 127, 0xf7});
      hasSetup = true;
      hasMidiSetup = true;
    }
    return !writer.full;
  }

  bool sampleFile(Input& args, bool emit) {
    const int octave = args.number();
    args.spaces();
    const int letter = upper(args.peek());
    if (!inRange(octave, -1, 9) || !inRange(letter, 'A', 'G')) return false;
    ++args.p;
    int key = (octave + 1) * 12 + kSemitones[letter - 'A'];
    for (args.spaces(); args.peek() == '#' || args.peek() == '+' || args.peek() == '-';
         args.spaces()) {
      key += *args.p++ == '-' ? -1 : 1;
    }
    if (!inRange(key, 0, 127)) return false;
    while (args.consume('=') || args.consume(',') || args.consume(':')) args.spaces();
    Input number = args;
    if (number.number() != kMissing || args.peek() == '.' || args.peek() == '#') return false;
    const uint8_t* name = args.p;
    while (!args.done() && args.peek() > ' ' && args.peek() != ',') ++args.p;
    const uint8_t* end = args.p;
    args.spaces();
    if (name == end || !args.done()) return false;
    if (emit) {
      // Z-MUSIC v2 の $40。加工なしで、ファイルを指定キーへ割り当てる。
      writer.put(0x40);
      writer.word(sampleBank + key);
      writer.bytes({0, 0, 0, 0});        // ピッチ、音量
      writer.bytes({0, 0, 0xff, 0xff});  // ミックス位置、ミックス先
      writer.bytes({0, 0, 0, 0});        // 切り出し位置、サイズ
      writer.put(0);                    // 逆再生
      writer.bytes({0, 0, 0, 0});        // フェード
      for (; name < end; ++name) writer.put(*name);
      writer.put(0);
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

  bool voice(Input& args, int kind, bool braced = false, bool emit = true) {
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
    while (!args.done() && (!braced || args.peek() != '}') && count < sizeof(params)) {
      const int value = args.number();
      if (!inRange(value, -128, 255)) return false;
      params[count++] = value;
      args.separators();
    }
    if ((braced ? !args.consume('}') : !args.done()) || count < (kind == '@' ? 46u : 55u)) return false;
    if (!emit) return true;
    hasVoices = true;
    writer.bytes({kind == '@' ? 0x1bu : 0x04u, static_cast<unsigned>(index)});
    for (uint8_t value : params) writer.put(value);
    return true;
  }

  bool assign(Input args) {
    args.spaces();
    int ch;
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
      else if (midiChannelBase && number <= 25) ch = number <= 16 ? number + 8 : number - 17;
      else ch = number - 1;
    }
    args.separators();
    const int track = args.number();
    args.spaces();
    if (!inRange(track, 1, kTrackCount) || !args.done()) return false;
    // 原版の無番号アサインは PCM8 チャンネルを順に消費する。
    if (ch == kPcm8FirstChannel) nextAdpcm = 2;
    if (ch == kAdpcmChannel && nextAdpcm <= 8) {
      ch = pcm8Channel(nextAdpcm++);
    }
    channel[track - 1] = ch;
    return true;
  }

  bool common(Input args, int type) {
    // (S...) は ZMS 実行時の停止操作で、ZMD2 の演奏データには含めない。
    if (type == 'S') hasSetup = true;
    if (type == 'I' || type == 'M' || type == 'S') return true;
    if (type == 'A') return assign(args);
    if (type == '@' || type == 'V') return voice(args, type);
    const int value = args.number();
    args.spaces();
    if (!args.done()) return false;
    if (type == 'B' && (value == kMissing || inRange(value, 0, 1))) {
      midiChannelBase = value == 1;
      return true;
    }
    if (type == 'O' && inRange(value, 20, 300)) {
      writer.put(5);
      writer.word(value);
      return true;
    }
    if (type == 'Z' && inRange(value, 1, 254)) {
      whole = value;
      const uint32_t base = 15000000u / whole;
      writer.bytes({0x42, static_cast<unsigned>(whole)});
      writer.word(base >> 16);
      writer.word(base);
      return true;
    }
    return false;
  }

  bool scan(int trackId) {
    const bool commonPass = trackId < 0;
    fmMasterVolume = 255;
    bool selected[kTrackCount] = {};
    Track track(writer, whole, !commonPass && isAdpcm(channel[trackId]), trackNumbers);
    Input in = source;
    for (in.spaces(); !in.done(); in.spaces()) {
      const uint8_t* start = in.p;
      if ((in.peek() == '.' || in.peek() == '#') && atLineStart(start)) {
        ++in.p;
        if (!directive(in, commonPass)) return fail(start, "unsupported ZMS directive");
      } else if (const int type = controlType(in)) {
        ++in.p;
        in.spaces();
        ++in.p;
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
        if (type == 'P') break;
        if (type == 'T') {
          for (bool& active : selected) active = false;
          do {
            const int number = args.number();
            if (!inRange(number, 1, kTrackCount)) return fail(start, "invalid track number");
            selected[number - 1] = true;
            args.separators();
          } while (!args.done());
        } else if (commonPass && !common(args, type)) {
          return fail(start, "invalid ZMS command");
        }
      } else if (commonPass) {
        for (int i = 0; i < kTrackCount; ++i) hasMml[i] |= selected[i];
        // Skip an entire MML portamento group during the common pass.
        if (in.consume('(')) {
          while (!in.done() && !in.consume(')')) ++in.p;
        } else {
          ++in.p;
        }
      } else if (selected[trackId]) {
        track.fmMasterVolume = fmMasterVolume;
        if (!track.token(in)) return fail(start, "invalid or unsupported MML command");
      } else {
        if (in.consume('(')) {
          while (!in.done() && !in.consume(')')) ++in.p;
        } else {
          ++in.p;
        }
      }
      if (writer.full) return fail(start, "ZMD2 output exceeds capacity");
    }
    // 原版では :| がない分岐のオフセットを 0 のまま残す。
    return true;
  }

  bool hasSupportedMml(int track) const {
    return hasMml[track] && (inRange(channel[track], 0, 7) || isAdpcm(channel[track]));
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
      trackNumbers[i] = hasSupportedMml(i) ? count++ : 0xff;
    }
    unassignedMml = hasTrackData && !hasAssignedMml;
    // 音色定義専用や未割り当ての ZMS は、トラック数0でも共通データを開ける。
    if (!count && !unassignedMml && !hasMidiSetup && (hasTrackData || (!hasVoices && !hasSetup)))
      return fail(source.p, "no FM or ADPCM tracks");
    writer.put(0xff);
    if (writer.pos & 1) writer.put(0xff);
    writer.word(count);
    size_t entry = writer.pos;
    for (unsigned i = 0; i < count * 6; ++i) writer.put(0);
    if (writer.full) return fail(source.p, "ZMD2 output exceeds capacity");
    // (T...) が同じトラックを何度も選べるため、トラックごとに走査して連続領域へ出力。
    for (int i = 0; i < kTrackCount; ++i) {
      if (!hasSupportedMml(i)) continue;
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
  if (!source || !length || !dest) return 0;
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
