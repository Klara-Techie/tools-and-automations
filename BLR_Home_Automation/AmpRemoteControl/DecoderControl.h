#pragma once

#include <Arduino.h>
#include <cstring>
#include <initializer_list>

// Direct 3.3 V logic connections; see README.md for wiring and the LED polarity assumption.
constexpr bool kDecoderEnabled = true;
constexpr int kDecoderAPin = 25;
constexpr int kDecoderBPin = 26;
constexpr int kDecoderDolbyPin = 32;
constexpr int kDecoderDtsPin = 33;
constexpr int kDecoderPcmPin = 34;

class DecoderControl {
 public:
  enum class Source { Arc, Optical, Coaxial, Aux };

  static const char *sourceName(Source source) {
    switch (source) {
      case Source::Arc: return "arc";
      case Source::Optical: return "optical";
      case Source::Coaxial: return "coaxial";
      case Source::Aux: return "aux";
    }
    return "";
  }

  static bool parseSource(const char *name, Source &source) {
    if (!name) return false;
    for (Source value : {Source::Arc, Source::Optical, Source::Coaxial, Source::Aux}) {
      if (std::strcmp(name, sourceName(value)) == 0) {
        source = value;
        return true;
      }
    }
    return false;
  }

  void begin() {
    if (!kDecoderEnabled) return;
    // Start on ARC (A LOW, B LOW).
    digitalWrite(kDecoderAPin, LOW);
    digitalWrite(kDecoderBPin, LOW);
    pinMode(kDecoderAPin, OUTPUT);
    pinMode(kDecoderBPin, OUTPUT);
    for (int pin : {kDecoderDolbyPin, kDecoderDtsPin, kDecoderPcmPin})
      pinMode(pin, INPUT);  // External 3.3 V pull-ups, including input-only GPIO34.
    ready_ = true;
    startedAt_ = millis();
    sampledAt_ = startedAt_;
    candidateAt_ = startedAt_;
  }

  bool ready() const { return ready_; }
  Source source() const { return source_; }
  bool settling() const { return ready_ && millis() - startedAt_ < 1000; }

  void select(Source source) {
    source_ = source;
    const bool aHigh = source == Source::Optical || source == Source::Aux;
    const bool bHigh = source == Source::Coaxial || source == Source::Aux;
    digitalWrite(kDecoderAPin, aHigh ? HIGH : LOW);
    digitalWrite(kDecoderBPin, bHigh ? HIGH : LOW);
    startedAt_ = millis();
    candidateAt_ = startedAt_;
    sampledAt_ = startedAt_;
    stable_ = false;
  }

  void tick() {
    if (!ready_) return;
    const uint32_t now = millis();
    if (now - sampledAt_ < 20) return;
    sampledAt_ = now;
    const uint8_t mask = (digitalRead(kDecoderDolbyPin) == HIGH ? 1 : 0) |
                         (digitalRead(kDecoderDtsPin) == HIGH ? 2 : 0) |
                         (digitalRead(kDecoderPcmPin) == HIGH ? 4 : 0);
    if (mask != candidate_) {
      candidate_ = mask;
      candidateAt_ = now;
    }
    if (now - candidateAt_ >= 120) {
      mask_ = candidate_;
      stable_ = true;
    }
  }

  const char *format() const {
    if (!ready_) return "unavailable";
    if (settling() || !stable_) return "unknown";
    switch (mask_) {
      case 0: return "none";
      case 1: return "dolby";
      case 2: return "dts";
      case 4: return "pcm";
      default: return "conflict";
    }
  }

 private:
  bool ready_ = false;
  bool stable_ = false;
  Source source_ = Source::Arc;
  uint8_t candidate_ = 0;
  uint8_t mask_ = 0;
  uint32_t startedAt_ = 0;
  uint32_t sampledAt_ = 0;
  uint32_t candidateAt_ = 0;
};
