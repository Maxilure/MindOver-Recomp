// =============================================================================
// arabic_text.h -- Arabic in the Mod Kit's window: shown joined and right to
//                  left, and typed the same way
// =============================================================================
//
// The kit's window library (ImGui) draws a text as a row of separate letters,
// first letter leftmost: Arabic came out as boxes (no such letters in the
// desktop font), and with a font for it, backwards and unjoined. Here:
//
//   * ROWS. Rows() turns a text into finished rows: every letter in its joined
//     shape, its vowel marks (harakat) on it, the row in the order it is drawn
//     from left to right (numbers and Latin words keep theirs). The rules are
//     the game's own (src/language/arabic_rules.h), so a line reads here as it
//     does in the game. Button tags ({A}) are kept whole when asked for.
//   * LABELS. TextAnyLanguage() = ImGui::TextUnformatted for any language.
//   * BOXES. InputText() / InputTextMultiline(): ImGui's own text box does the
//     typing, the clipboard and undo; when the text has Arabic in it, its
//     letters, cursor and selection are made invisible and drawn by us, and
//     what depends on WHERE a letter is (clicks, arrow keys, Home / End) is
//     answered from our rows. Without Arabic it is the plain ImGui box.
// =============================================================================
#pragma once

#include <imgui.h>

#include <string>
#include <string_view>
#include <vector>

namespace arabic_text {

// Is there an Arabic letter in it?
bool HasArabic(std::string_view text);

// For searching: the text without its vowel marks (so "كراش" finds "كْراش").
std::string WithoutMarks(std::string_view text);

// One thing drawn in a row: a letter with its marks, or a button tag.
struct Glyph {
  ImWchar letter = 0;             // the shape to draw (0 = a tag)
  std::vector<ImWchar> marks;     // on it
  std::string_view tag;           // "{A}", when it is one
  int from = 0, to = 0;           // its bytes in the text
  float x = 0, width = 0;         // from the row's left end
  bool right_to_left = false;
};
struct Row {
  std::vector<Glyph> glyphs;      // leftmost first
  int from = 0, to = 0;           // its bytes (`to` = before the line break, or the next row's start)
  float width = 0;
};

// How wide a tag is drawn ("{A}" -> pixels); none = tags are ordinary letters.
using TagWidth = float (*)(void* user, std::string_view tag);

// `text` in rows at most `max_width` wide (<= 0: only its own line breaks).
std::vector<Row> Rows(ImFont* font, float size, std::string_view text, float max_width, TagWidth tag_width = nullptr,
                      void* user = nullptr);
// One letter of a row whose left end is at (x, y).
void DrawGlyph(ImDrawList* dl, ImFont* font, float size, float x, float y, ImU32 colour, const Glyph& glyph);
void DrawRow(ImDrawList* dl, ImFont* font, float size, float x, float y, ImU32 colour, const Row& row);

// A label in the current font and text colour; cut at `max_width` (its end is
// left out) when > 0. Takes one row, like TextUnformatted.
void TextAnyLanguage(const std::string& text, float max_width = 0);
// A list's entry, for any language.
bool Selectable(const std::string& text, bool selected);
// A tooltip with words of any language.
void SetTooltip(const std::string& text);

// ImGui's text boxes for any language (the same arguments).
bool InputText(const char* label, const char* hint, std::string* text, ImGuiInputTextFlags flags = 0);
bool InputTextMultiline(const char* label, std::string* text, const ImVec2& size, ImGuiInputTextFlags flags = 0,
                        ImGuiInputTextCallback callback = nullptr, void* user = nullptr);

}  // namespace arabic_text
