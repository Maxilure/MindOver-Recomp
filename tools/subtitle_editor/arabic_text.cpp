// =============================================================================
// arabic_text.cpp -- see arabic_text.h
// =============================================================================
#include "arabic_text.h"

#include <imgui_internal.h>  // the text box's window, the keys' state
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "language/arabic_rules.h"
#include "subtitles/button_tags.h"

namespace arabic_text {
namespace {

// A button tag's place in the reading order: a sign without a direction.
constexpr char16_t kTagSign = 0xFFFC;

// A letter on its way into a row, in reading order.
struct Unit {
  ImWchar letter = 0;
  char16_t order = 0;  // what the reading-order rules see
  std::vector<ImWchar> marks;
  std::string_view tag;
  int from = 0, to = 0;
  const arabic::Letter* shapes = nullptr;
  ImWchar first = 0;  // its first joined shape (0 = not an Arabic letter)
  int forms = 0;
  float width = 0;
};

// Arabic's marks that sit UNDER the letter.
bool Under(ImWchar mark) { return mark == 0x064D || mark == 0x0650 || mark == 0x0656; }

// The text as units: letters in their joined shapes, marks on them, lam + alef
// as one. (The same steps as the game's Shape(), src/language/arabic.cpp; the
// game draws a letter with its marks as ONE picture, a desktop font has them
// apart.)
std::vector<Unit> Units(ImFont* font, float size, std::string_view text, TagWidth tag_width, void* user) {
  std::vector<std::pair<size_t, size_t>> tags;
  if (tag_width) {
    button_tags::ForEach(text, [&](size_t at, size_t length, const button_tags::Tag* tag) {
      if (tag) tags.push_back({at, length});
    });
  }
  std::vector<Unit> units;
  size_t next_tag = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  for (const char* at = begin; at < end;) {
    const int from = int(at - begin);
    if (next_tag < tags.size() && size_t(from) == tags[next_tag].first) {
      Unit u;
      u.tag = text.substr(tags[next_tag].first, tags[next_tag].second);
      u.order = kTagSign;
      u.from = from;
      u.to = from + int(u.tag.size());
      u.width = tag_width(user, u.tag);
      units.push_back(std::move(u));
      at += units.back().tag.size();
      ++next_tag;
      continue;
    }
    unsigned c = 0;
    at += std::max(1, ImTextCharFromUtf8(&c, at, end));
    const int to = int(at - begin);
    const char16_t c16 = c < 0x10000 ? char16_t(c) : u'\uFFFD';
    if (arabic::IsMark(c16) && !units.empty() && units.back().order != u'\n') {
      units.back().marks.push_back(ImWchar(c));
      units.back().to = to;
      continue;
    }
    if (!units.empty() && units.back().order == arabic::kLam) {
      const auto* la = std::find_if(std::begin(arabic::kLamAlef), std::end(arabic::kLamAlef),
                                    [&](const arabic::LamAlef& l) { return l.alef == c16; });
      if (la != std::end(arabic::kLamAlef)) {
        Unit& lam = units.back();
        lam.first = la->first;
        lam.forms = 2;
        lam.order = la->first;
        lam.to = to;
        continue;
      }
    }
    Unit u;
    u.letter = ImWchar(c);
    u.order = c16;
    u.from = from;
    u.to = to;
    if (const arabic::Letter* l = arabic::Find(c16)) {
      u.first = l->first;
      u.forms = l->forms;
    }
    units.push_back(std::move(u));
  }
  // Each letter's shape from its neighbours: +0 alone, +1 end, +2 start, +3 middle.
  const auto joins_next = [](const Unit& u) { return u.forms == 4 || u.order == arabic::kTatweel; };
  const auto joins_previous = [](const Unit& u) { return u.forms >= 2 || u.order == arabic::kTatweel; };
  ImFontBaked* baked = font->GetFontBaked(size);
  const float scale = size / baked->Size;
  for (size_t i = 0; i < units.size(); ++i) {
    Unit& u = units[i];
    if (u.first) {
      const bool before = i > 0 && joins_next(units[i - 1]) && joins_previous(u);
      const bool after = i + 1 < units.size() && joins_next(u) && joins_previous(units[i + 1]);
      const ImWchar plain = u.letter;
      u.letter = ImWchar(u.first + (before ? 1 : 0) + (after ? 2 : 0));
      // (A font without the joined shapes: better the plain letter than a box.)
      if (!font->IsGlyphInFont(u.letter) && font->IsGlyphInFont(plain)) u.letter = plain;
    }
    if (u.letter && u.order != u'\n') {
      if (const ImFontGlyph* g = baked->FindGlyph(u.letter)) u.width = g->AdvanceX * scale;
    }
  }
  return units;
}

// Units [a, b) of one row, put in drawing order.
Row MakeRow(const std::vector<Unit>& units, size_t a, size_t b, int from, int to) {
  Row row;
  row.from = from;
  row.to = to;
  const int count = int(b - a);
  std::u16string line;
  bool any_right = false;
  for (size_t i = a; i < b; ++i) {
    // « » turn round like brackets: the rules know the game's own codes for them.
    const char16_t c = units[i].order;
    line += c == 0x00AB ? char16_t(0xE140) : c == 0x00BB ? char16_t(0xE141) : c;
    any_right |= arabic::DirOf(c) == arabic::Dir::kRight;
  }
  std::vector<arabic::Placed> order;
  if (any_right) {
    arabic::VisualOrder(line.data(), count, &order);  // (rightmost first)
    std::reverse(order.begin(), order.end());
  } else {
    for (int i = 0; i < count; ++i) order.push_back({i, line[size_t(i)]});
  }
  std::vector<int> place(size_t(count), 0);
  for (int k = 0; k < count; ++k) place[size_t(order[size_t(k)].from)] = k;
  for (const arabic::Placed& p : order) {
    const Unit& u = units[a + size_t(p.from)];
    Glyph g;
    g.letter = u.letter;
    if (p.as != line[size_t(p.from)]) {
      g.letter = p.as == 0xE140 ? 0x00AB : p.as == 0xE141 ? 0x00BB : p.as;
    }
    g.marks = u.marks;
    g.tag = u.tag;
    g.from = u.from;
    g.to = u.to;
    g.x = row.width;
    g.width = u.width;
    // Which way it reads = on which side its neighbour stands.
    const int i = p.from;
    if (any_right) {
      const arabic::Dir dir = arabic::DirOf(line[size_t(i)]);
      const bool runs_on = (i + 1 < count && place[size_t(i) + 1] == place[size_t(i)] + 1) ||
                           (i > 0 && place[size_t(i)] == place[size_t(i) - 1] + 1);
      g.right_to_left = dir == arabic::Dir::kRight || (dir == arabic::Dir::kNeutral && !runs_on);
    }
    row.width += u.width;
    row.glyphs.push_back(std::move(g));
  }
  return row;
}

// Where the text cursor stands for byte `at`, from the row's left end.
float CaretX(const Row& row, int at, bool box_right_to_left) {
  const Glyph* last = nullptr;
  for (const Glyph& g : row.glyphs) {
    if (at == g.from) return g.right_to_left ? g.x + g.width : g.x;
    if (at > g.from && at < g.to) {
      if (!g.marks.empty()) return g.right_to_left ? g.x : g.x + g.width;  // (behind the letter, before a mark)
      return g.x + g.width * 0.5f;                                        // inside lam + alef
    }
    if (!last || g.to > last->to) last = &g;
  }
  if (!last) return 0;
  (void)box_right_to_left;
  return last->right_to_left ? last->x : last->x + last->width;
}

// The byte a click at `x` (from the row's left end) means.
int ByteAt(const Row& row, float x) {
  if (row.glyphs.empty()) return row.from;
  const Glyph* hit = &row.glyphs.back();
  for (const Glyph& g : row.glyphs) {
    if (x < g.x + g.width) {
      hit = &g;
      break;
    }
  }
  const bool left_half = x < hit->x + hit->width * 0.5f;
  return left_half == hit->right_to_left ? hit->to : hit->from;
}

int RowOf(const std::vector<Row>& rows, int at) {
  int found = 0;
  for (int r = 0; r < int(rows.size()); ++r)
    if (at >= rows[size_t(r)].from) found = r;
  return found;
}

// --- the box --------------------------------------------------------------------

// What a box of ours keeps between frames.
struct BoxState {
  float scroll_x = 0, scroll_y = 0;
  float keep_x = -1;  // Up / Down stay in this column (from the box's left), < 0 = take the cursor's
  int anchor = 0;     // where a selection by mouse began
  int caret = -1, select_from = 0, select_to = 0;
};
std::unordered_map<ImGuiID, BoxState> g_boxes;

// One call of the box, for the callback that runs inside it.
struct Box {
  BoxState* state;
  ImVec2 inner;       // the text area's corner, on the screen
  float width, height;
  bool multiline;
  bool up = false, down = false, home = false, end = false, shift = false;
  int clicks = 0;     // 1 / 2 / 3 = a click, double, triple this frame
  bool dragging = false;
  ImGuiInputTextCallback callback = nullptr;
  void* user = nullptr;
  ImGuiInputTextFlags flags = 0;
};

std::vector<Row> BoxRows(const Box& box, std::string_view text) {
  return Rows(ImGui::GetFont(), ImGui::GetFontSize(), text, box.multiline ? box.width : 0);
}
// A row's left end: text with Arabic starts at the right.
float RowLeft(const Box& box, const Row& row, bool right) {
  return box.inner.x + (right ? box.width - row.width : 0) + box.state->scroll_x;
}

int InsideBox(ImGuiInputTextCallbackData* data) {
  Box& box = *static_cast<Box*>(data->UserData);
  BoxState& s = *box.state;
  int answer = 0;
  if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways) {
    const std::string_view text(data->Buf, size_t(data->BufTextLen));
    if (HasArabic(text)) {
      const std::vector<Row> rows = BoxRows(box, text);
      const float line = ImGui::GetTextLineHeight();
      const auto at_mouse = [&] {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const int r = std::clamp(int(std::floor((mouse.y - box.inner.y + s.scroll_y) / line)), 0, int(rows.size()) - 1);
        return ByteAt(rows[size_t(r)], mouse.x - RowLeft(box, rows[size_t(r)], true));
      };
      const auto put = [&](int caret, bool keep_selection) {
        const int other = data->SelectionStart != data->SelectionEnd
                              ? (data->SelectionEnd == data->CursorPos ? data->SelectionStart : data->SelectionEnd)
                              : data->CursorPos;
        data->CursorPos = caret;
        data->SelectionStart = keep_selection ? other : caret;
        data->SelectionEnd = caret;
      };
      if (box.clicks == 1 && !box.shift) {
        s.anchor = at_mouse();
        put(s.anchor, false);
      } else if (box.clicks == 2 || box.clicks >= 3) {
        // A word / everything.
        int a = at_mouse(), b = a;
        const auto space = [&](int i) { return text[size_t(i)] == ' ' || text[size_t(i)] == '\n'; };
        if (box.clicks >= 3) a = 0, b = int(text.size());
        while (a > 0 && !space(a - 1)) --a;
        while (b < int(text.size()) && !space(b)) ++b;
        s.anchor = a;
        data->SelectionStart = a;
        data->SelectionEnd = data->CursorPos = b;
      } else if (box.dragging || box.clicks == 1) {
        data->CursorPos = data->SelectionEnd = at_mouse();
        data->SelectionStart = s.anchor;
      }
      const int r = RowOf(rows, data->CursorPos);
      const Row& row = rows[size_t(r)];
      if (box.up || box.down) {
        if (s.keep_x < 0) s.keep_x = RowLeft(box, row, true) + CaretX(row, data->CursorPos, true) - box.inner.x;
        const int to = r + (box.down ? 1 : -1);
        int caret = to < 0 ? 0 : int(text.size());
        if (to >= 0 && to < int(rows.size())) {
          caret = ByteAt(rows[size_t(to)], box.inner.x + s.keep_x - RowLeft(box, rows[size_t(to)], true));
        }
        put(caret, box.shift);
      } else if (data->CursorPos != s.caret) {
        s.keep_x = -1;
      }
      if (box.home) put(row.from, box.shift);
      if (box.end) put(row.glyphs.empty() ? row.from : row.to, box.shift);
      if (!box.dragging && !box.clicks) {
        // (Where a Shift+click or a later drag starts from.)
        s.anchor = data->SelectionStart != data->SelectionEnd && data->CursorPos == data->SelectionEnd
                       ? data->SelectionStart
                       : data->SelectionStart != data->SelectionEnd ? data->SelectionEnd : data->CursorPos;
      }
    }
    if ((box.flags & ImGuiInputTextFlags_CallbackAlways) && box.callback) {
      data->UserData = box.user;
      answer = box.callback(data);
    }
    s.caret = data->CursorPos;
    s.select_from = std::min(data->SelectionStart, data->SelectionEnd);
    s.select_to = std::max(data->SelectionStart, data->SelectionEnd);
  }
  return answer;
}

bool AnyBox(const char* label, const char* hint, std::string* text, ImVec2 size, bool multiline,
            ImGuiInputTextFlags flags, ImGuiInputTextCallback callback, void* user) {
  ImGuiContext& g = *ImGui::GetCurrentContext();
  ImGuiWindow* window = ImGui::GetCurrentWindow();
  const ImGuiID id = window->GetID(label);
  if (!HasArabic(*text)) {
    g_boxes.erase(id);
    return multiline ? ImGui::InputTextMultiline(label, text, size, flags, callback, user)
                     : ImGui::InputTextWithHint(label, hint, text, flags, callback, user);
  }
  const ImGuiStyle& style = g.Style;
  const float line = ImGui::GetTextLineHeight();
  const ImVec2 corner = ImGui::GetCursorScreenPos();
  if (!multiline) size = ImVec2(ImGui::CalcItemWidth(), line + style.FramePadding.y * 2);
  else size = ImGui::CalcItemSize(size, ImGui::CalcItemWidth(), line * 8 + style.FramePadding.y * 2);
  Box box;
  box.state = &g_boxes[id];
  box.inner = ImVec2(corner.x + style.FramePadding.x, corner.y + style.FramePadding.y);
  box.width = std::max(size.x - style.FramePadding.x * 2, line);
  box.height = size.y - style.FramePadding.y * 2;
  box.multiline = multiline;
  box.callback = callback;
  box.user = user;
  box.flags = flags;

  // KEYS. Left / Right are swapped while the box works: in Arabic the next
  // letter is to the LEFT. Up / Down / Home / End go by rows, and only we know
  // ours: the box doesn't get them.
  ImGuiIO& io = ImGui::GetIO();
  constexpr ImGuiKey kOurs[] = {ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,
                                ImGuiKey_DownArrow, ImGuiKey_Home,       ImGuiKey_End};
  ImGuiKeyData kept[std::size(kOurs)];
  const bool was_active = g.ActiveId == id;
  if (was_active) {
    const bool plain = !io.KeyCtrl;
    box.up = multiline && plain && ImGui::IsKeyPressed(ImGuiKey_UpArrow);
    box.down = multiline && plain && ImGui::IsKeyPressed(ImGuiKey_DownArrow);
    box.home = plain && ImGui::IsKeyPressed(ImGuiKey_Home);
    box.end = plain && ImGui::IsKeyPressed(ImGuiKey_End);
    for (size_t k = 0; k < std::size(kOurs); ++k) kept[k] = *ImGui::GetKeyData(kOurs[k]);
    *ImGui::GetKeyData(ImGuiKey_LeftArrow) = kept[1];
    *ImGui::GetKeyData(ImGuiKey_RightArrow) = kept[0];
    for (size_t k = 2; plain && k < std::size(kOurs); ++k) {
      ImGuiKeyData* key = ImGui::GetKeyData(kOurs[k]);
      key->Down = false;
      key->DownDuration = key->DownDurationPrev = -1.0f;
    }
  }
  box.shift = io.KeyShift;
  const ImRect frame(corner, ImVec2(corner.x + size.x, corner.y + size.y));
  const bool over = frame.Contains(io.MousePos);
  if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) box.clicks = std::clamp(int(io.MouseClickedCount[0]), 1, 3);
  box.dragging = was_active && !box.clicks && io.MouseDown[0] && io.MouseClickedPos[0].x >= frame.Min.x &&
                 frame.Contains(io.MouseClickedPos[0]) && io.MouseClickedLastCount[0] == 1 &&
                 (io.MouseDelta.x != 0 || io.MouseDelta.y != 0);

  const ImU32 colour = ImGui::GetColorU32(ImGuiCol_Text), caret_colour = ImGui::GetColorU32(ImGuiCol_InputTextCursor),
              selected = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
  const ImVec4 nothing(0, 0, 0, 0);
  ImGui::PushStyleColor(ImGuiCol_Text, nothing);
  ImGui::PushStyleColor(ImGuiCol_InputTextCursor, nothing);
  ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, nothing);
  // (Its own word wrap is off: rows of unjoined letters would be more than ours, with a scroll bar.)
  const ImGuiInputTextFlags all = (flags & ~ImGuiInputTextFlags_WordWrap) | ImGuiInputTextFlags_CallbackAlways;
  const bool changed = multiline ? ImGui::InputTextMultiline(label, text, size, all, InsideBox, &box)
                                 : ImGui::InputTextWithHint(label, hint, text, all, InsideBox, &box);
  ImGui::PopStyleColor(3);
  if (was_active) {
    for (size_t k = 0; k < std::size(kOurs); ++k) *ImGui::GetKeyData(kOurs[k]) = kept[k];
  }

  // THE PICTURE, over the box's own (a multi-line box is a window of its own).
  ImDrawList* dl = window->DrawList;
  if (multiline) {
    dl = nullptr;
    for (ImGuiWindow* child : window->DC.ChildWindows)
      if (child->ChildId == id) dl = child->DrawList;
  }
  if (!dl || !ImGui::IsRectVisible(frame.Min, frame.Max)) return changed;
  const bool active = g.ActiveId == id;
  const std::vector<Row> rows = BoxRows(box, *text);
  const bool right = HasArabic(*text);
  BoxState& s = *box.state;
  const int caret = std::clamp(s.caret, 0, int(text->size()));
  const int caret_row = RowOf(rows, caret);
  const float caret_x = CaretX(rows[size_t(caret_row)], caret, right);
  const float tall = line * float(rows.size());
  if (active) {  // the cursor stays in view
    const float y = line * float(caret_row);
    s.scroll_y = std::clamp(s.scroll_y, y + line - box.height, y);
    if (!multiline) {
      const float x = RowLeft(box, rows[0], right) + caret_x - box.inner.x;
      if (x < 0) s.scroll_x -= x;
      if (x > box.width) s.scroll_x -= x - box.width;
    }
  } else if (!multiline) {
    s.scroll_x = 0;
  }
  if (multiline && over && io.MouseWheel != 0 && tall > box.height) s.scroll_y -= io.MouseWheel * line * 2;
  s.scroll_y = std::clamp(s.scroll_y, 0.0f, std::max(0.0f, tall - box.height));
  ImFont* font = ImGui::GetFont();
  const float letter_size = ImGui::GetFontSize();
  dl->PushClipRect(frame.Min, frame.Max, false);
  dl->PushClipRect(window->ClipRect.Min, window->ClipRect.Max, true);
  for (size_t r = 0; r < rows.size(); ++r) {
    const Row& row = rows[r];
    const float x = RowLeft(box, row, right), y = box.inner.y + line * float(r) - s.scroll_y;
    if (y > frame.Max.y || y + line < frame.Min.y) continue;
    if (active && s.select_from < s.select_to) {
      for (const Glyph& q : row.glyphs) {
        if (q.from >= s.select_from && q.from < s.select_to) {
          dl->AddRectFilled(ImVec2(x + q.x, y), ImVec2(x + q.x + q.width, y + line), selected);
        }
      }
    }
    DrawRow(dl, font, letter_size, x, y, colour, row);
    if (active && int(r) == caret_row) {
      const ImGuiInputTextState* state = ImGui::GetInputTextState(id);
      const float blink = state ? state->CursorAnim : 0;
      if (!io.ConfigInputTextCursorBlink || blink <= 0 || std::fmod(blink, 1.2f) <= 0.8f) {
        dl->AddLine(ImVec2(std::floor(x + caret_x) + 0.5f, y + 1), ImVec2(std::floor(x + caret_x) + 0.5f, y + line - 1),
                    caret_colour, 1.5f);
      }
    }
  }
  dl->PopClipRect();
  dl->PopClipRect();
  return changed;
}

}  // namespace

bool HasArabic(std::string_view text) {
  // U+0600-06FF = lead bytes D8-DB.
  return std::any_of(text.begin(), text.end(), [](char c) { return uint8_t(c) >= 0xD8 && uint8_t(c) <= 0xDB; });
}

std::string WithoutMarks(std::string_view text) {
  if (!HasArabic(text)) return std::string(text);
  std::string out;
  const char* const end = text.data() + text.size();
  for (const char* at = text.data(); at < end;) {
    unsigned c = 0;
    const int length = std::max(1, ImTextCharFromUtf8(&c, at, end));
    if (c >= 0x10000 || !arabic::IsMark(char16_t(c))) out.append(at, size_t(length));
    at += length;
  }
  return out;
}

std::vector<Row> Rows(ImFont* font, float size, std::string_view text, float max_width, TagWidth tag_width,
                      void* user) {
  const std::vector<Unit> units = Units(font, size, text, tag_width, user);
  std::vector<Row> rows;
  size_t start = 0, space = SIZE_MAX;  // the row's first unit; behind its last space
  int from = 0;
  float width = 0;
  for (size_t i = 0; i < units.size(); ++i) {
    const Unit& u = units[i];
    if (u.order == u'\n') {
      rows.push_back(MakeRow(units, start, i, from, u.from));
      start = i + 1;
      from = u.to;
      space = SIZE_MAX;
      width = 0;
      continue;
    }
    width += u.width;
    if (max_width > 0 && width > max_width && u.order != u' ' && i > start) {
      const size_t cut = space != SIZE_MAX ? space : i;  // (a word wider than the row: cut where it is full)
      rows.push_back(MakeRow(units, start, cut, from, units[cut].from));
      // (A row cut in the middle of a text ends before its last space: End stays on it.)
      if (cut > start && units[cut - 1].order == u' ') rows.back().to = units[cut - 1].from;
      start = cut;
      from = units[cut].from;
      space = SIZE_MAX;
      width = 0;
      for (size_t k = cut; k <= i; ++k) width += units[k].width;
    }
    if (u.order == u' ') space = i + 1;
  }
  rows.push_back(MakeRow(units, start, units.size(), from, int(text.size())));
  return rows;
}

void DrawGlyph(ImDrawList* dl, ImFont* font, float size, float x, float y, ImU32 colour, const Glyph& glyph) {
  if (!glyph.letter) return;
  x += glyph.x;
  font->RenderChar(dl, size, ImVec2(x, y), colour, glyph.letter);
  if (glyph.marks.empty()) return;
  // THE MARKS, centred on their letter, clear of it, a second one clear of the
  // first. (A desktop font tells programs where each mark goes on each letter;
  // the kit's window library doesn't read that part of a font.)
  ImFontBaked* baked = font->GetFontBaked(size);
  const float scale = size / baked->Size;
  const ImFontGlyph* letter = baked->FindGlyph(glyph.letter);
  if (!letter) return;
  const float middle = (letter->X0 + letter->X1) * 0.5f, gap = baked->Size * 0.02f;
  float above = letter->Y0, below = letter->Y1;
  // A shadda sits on the letter, the other mark on the shadda.
  std::vector<ImWchar> marks = glyph.marks;
  std::stable_sort(marks.begin(), marks.end(), [](ImWchar a, ImWchar b) { return a == 0x0651 && b != 0x0651; });
  for (const ImWchar mark : marks) {
    // (Asked by name: FindGlyph's answer may move when it adds a letter.)
    const ImFontGlyph* found = baked->FindGlyphNoFallback(mark);
    if (!found) continue;
    const ImFontGlyph m = *found;
    const float dx = middle - (m.X0 + m.X1) * 0.5f;
    float dy = 0;
    if (Under(mark)) {
      dy = std::max(0.0f, below + gap - m.Y0);
      below = m.Y1 + dy;
    } else {
      dy = std::min(0.0f, above - gap - m.Y1);
      above = m.Y0 + dy;
    }
    font->RenderChar(dl, size, ImVec2(x + dx * scale + 0.5f, y + dy * scale), colour, mark);
  }
}

void DrawRow(ImDrawList* dl, ImFont* font, float size, float x, float y, ImU32 colour, const Row& row) {
  for (const Glyph& g : row.glyphs) DrawGlyph(dl, font, size, x, y, colour, g);
}

void TextAnyLanguage(const std::string& text, float max_width) {
  if (!HasArabic(text)) {
    ImGui::TextUnformatted(text.c_str());
    return;
  }
  ImFont* font = ImGui::GetFont();
  const float size = ImGui::GetFontSize();
  const std::vector<Row> rows = Rows(font, size, text, max_width);
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const float width = max_width > 0 ? max_width : rows[0].width;
  // (More than fits: the first row, which is the beginning; starts at the right like any Arabic.)
  DrawRow(ImGui::GetWindowDrawList(), font, size, at.x + width - rows[0].width, at.y, ImGui::GetColorU32(ImGuiCol_Text),
          rows[0]);
  ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
}

bool Selectable(const std::string& text, bool selected) {
  if (!HasArabic(text)) return ImGui::Selectable(text.c_str(), selected);
  const Row row = Rows(ImGui::GetFont(), ImGui::GetFontSize(), text, 0)[0];
  const ImVec2 at = ImGui::GetCursorScreenPos();
  ImGui::PushID(text.c_str());
  const bool picked = ImGui::Selectable("##entry", selected, 0, ImVec2(std::max(row.width, ImGui::GetContentRegionAvail().x), 0));
  ImGui::PopID();
  DrawRow(ImGui::GetWindowDrawList(), ImGui::GetFont(), ImGui::GetFontSize(), at.x, at.y, ImGui::GetColorU32(ImGuiCol_Text), row);
  return picked;
}

void SetTooltip(const std::string& text) {
  if (!HasArabic(text)) {
    ImGui::SetTooltip("%s", text.c_str());
    return;
  }
  if (!ImGui::BeginTooltip()) return;
  for (size_t at = 0; at <= text.size();) {
    const size_t end = std::min(text.find('\n', at), text.size());
    TextAnyLanguage(text.substr(at, end - at));
    at = end + 1;
  }
  ImGui::EndTooltip();
}

bool InputText(const char* label, const char* hint, std::string* text, ImGuiInputTextFlags flags) {
  return AnyBox(label, hint, text, ImVec2(0, 0), false, flags, nullptr, nullptr);
}

bool InputTextMultiline(const char* label, std::string* text, const ImVec2& size, ImGuiInputTextFlags flags,
                        ImGuiInputTextCallback callback, void* user) {
  return AnyBox(label, nullptr, text, size, true, flags, callback, user);
}

}  // namespace arabic_text
