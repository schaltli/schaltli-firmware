#pragma once
// Which font file draws a font id, from the DDF's device.json - pure, so it
// runs on the PC too (test/test_font_index).
//
// A DDF font may list in `replaces` the ids of fonts it stands in for: the
// colour boards' 4-bit faces replace their 1-bit ones (designer
// docs/2026-11-01-4bit-fonts.md, 2026-11-02). A project still on a board names
// the old ids until the next deploy brings it migrated. While the old font
// is still declared it draws as it was made; once a DDF drops it (T14), the
// font that replaces it draws instead, so every text keeps drawing.
//
// Templated on the string type: Arduino's String on the board, std::string in
// the native tests.

#include <ArduinoJson.h>
#include <map>

namespace fontindex {

// What device.json says of a font's face: its line, its family, bold or not.
template <typename Str>
struct Face {
  int ascent = 0;
  int descent = 0;
  Str family;
  bool bold = false;
  int line() const { return ascent + descent; }
};

template <typename Str>
struct Index {
  std::map<Str, Str> fileById;    // declared id -> its file in the DDF zip
  std::map<Str, Str> replacedBy;  // old id -> the declared id replacing it
  Str firstId;                    // the first font declared, the fallback
  std::map<Str, Face<Str>> faceById;
};

// Reads device.json's `fonts`. A font without id or file is skipped; an old
// id two fonts both claim goes to the first (the build tool gives each one
// exactly one).
template <typename Str>
void read(JsonArrayConst fonts, Index<Str>& out) {
  for (JsonObjectConst font : fonts) {
    const char* id = font["id"] | "";
    const char* file = font["file"] | "";
    if (!*id || !*file) continue;
    out.fileById[Str(id)] = Str(file);
    if (out.firstId.length() == 0) out.firstId = Str(id);
    Face<Str> face;
    face.ascent = font["ascent"] | 0;
    face.descent = font["descent"] | 0;
    face.family = Str(font["family"] | "");
    const char* weight = font["weight"] | "";
    face.bold = Str(weight) == Str("bold");
    out.faceById[Str(id)] = face;
    for (JsonVariantConst old : font["replaces"].as<JsonArrayConst>()) {
      const char* oldId = old | "";
      if (*oldId && out.replacedBy.find(Str(oldId)) == out.replacedBy.end()) out.replacedBy[Str(oldId)] = Str(id);
    }
  }
}

// The declared id that draws `id`: itself when declared, else the font that
// replaces it, else empty (the caller falls back to firstId).
// A font for text the firmware draws itself, with no project to name one
// (the device settings, designer docs/2026-11-18-device-settings.md): of the
// family the DDF declares first - its own text face, whatever the device -
// the tallest line no taller than `maxLine`, bold or regular as asked
// (either weight when the family has none of it); the smallest when none
// fits. "" when the DDF declares no metrics.
template <typename Str>
Str pickFace(const Index<Str>& index, int maxLine, bool bold) {
  const auto first = index.faceById.find(index.firstId);
  if (first == index.faceById.end()) return Str();
  const Str& family = first->second.family;
  // Pass 0 the weight asked for, pass 1 either: the tallest that fits.
  for (int pass = 0; pass < 2; pass++) {
    Str best;
    int bestLine = -1;
    for (const auto& entry : index.faceById) {
      const Face<Str>& f = entry.second;
      if (f.family != family || f.line() <= 0 || (pass == 0 && f.bold != bold)) continue;
      if (f.line() <= maxLine && f.line() > bestLine) best = entry.first, bestLine = f.line();
    }
    if (best.length() > 0) return best;
  }
  // None fits: the smallest of the family.
  Str smallest;
  int smallestLine = 1 << 30;
  for (const auto& entry : index.faceById) {
    const Face<Str>& f = entry.second;
    if (f.family == family && f.line() > 0 && f.line() < smallestLine) smallest = entry.first, smallestLine = f.line();
  }
  return smallest;
}

template <typename Str>
Str resolve(const Index<Str>& index, const Str& id) {
  if (index.fileById.find(id) != index.fileById.end()) return id;
  const auto by = index.replacedBy.find(id);
  if (by != index.replacedBy.end() && index.fileById.find(by->second) != index.fileById.end()) return by->second;
  return Str();
}

}  // namespace fontindex
