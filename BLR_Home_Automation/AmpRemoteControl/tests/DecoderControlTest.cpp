#include "../DecoderControl.h"

#include <cassert>
#include <iostream>
#include <string>

namespace {
uint32_t now = 0;
int pins[40] = {};
int modes[40] = {};
void advance(DecoderControl &decoder, uint32_t ms) {
  now += ms;
  decoder.tick();
}
}

unsigned long millis() { return now; }
void pinMode(int pin, int mode) { modes[pin] = mode; }
void digitalWrite(int pin, int value) { pins[pin] = value; }
int digitalRead(int pin) { return pins[pin]; }

int main() {
  DecoderControl decoder;
  assert(std::string(decoder.format()) == "unavailable");
  pins[32] = pins[33] = pins[34] = HIGH;
  decoder.begin();
  assert(modes[25] == OUTPUT && modes[26] == OUTPUT && modes[34] == INPUT);
  assert(pins[25] == LOW && pins[26] == LOW);
  assert(std::string(decoder.format()) == "unknown");
  advance(decoder, 999);
  assert(decoder.settling());
  advance(decoder, 1);
  assert(std::string(decoder.format()) == "none");

  DecoderControl::Source source;
  assert(!DecoderControl::parseSource(nullptr, source));
  assert(!DecoderControl::parseSource("invalid", source));
  const char *names[] = {"arc", "optical", "coaxial", "aux"};
  const int outputs[][2] = {{LOW, LOW}, {LOW, HIGH}, {HIGH, LOW}, {HIGH, HIGH}};
  for (int i = 0; i < 4; ++i) {
    assert(DecoderControl::parseSource(names[i], source));
    decoder.select(source);
    assert(pins[25] == outputs[i][0] && pins[26] == outputs[i][1]);
    assert(std::string(DecoderControl::sourceName(decoder.source())) == names[i]);
    assert(std::string(decoder.format()) == "unknown");
    advance(decoder, 1000);
  }

  pins[32] = LOW;
  advance(decoder, 20);
  advance(decoder, 119);
  assert(std::string(decoder.format()) == "none");
  advance(decoder, 20);
  assert(std::string(decoder.format()) == "dolby");
  pins[32] = HIGH;
  pins[33] = LOW;
  advance(decoder, 20);
  advance(decoder, 120);
  assert(std::string(decoder.format()) == "dts");
  pins[34] = LOW;
  advance(decoder, 20);
  advance(decoder, 120);
  assert(std::string(decoder.format()) == "conflict");
  pins[33] = HIGH;
  advance(decoder, 20);
  advance(decoder, 120);
  assert(std::string(decoder.format()) == "pcm");
  pins[34] = HIGH;
  advance(decoder, 20);
  pins[34] = LOW;
  advance(decoder, 20);
  advance(decoder, 120);
  assert(std::string(decoder.format()) == "pcm");

  now = UINT32_MAX - 500;
  decoder.select(DecoderControl::Source::Arc);
  advance(decoder, 999);
  assert(decoder.settling());
  advance(decoder, 21);
  assert(!decoder.settling());
  assert(std::string(decoder.format()) == "pcm");
  std::cout << "Decoder control tests passed\n";
}
