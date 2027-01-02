// =============================================================================
// tools/mod_kit/text_page.cpp -- see text_page.h
// =============================================================================
#include "text_page.h"

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>

#include "icons.h"
#include "arabic_text.h"
#include "subtitle_texts.h"  // MissingFontCharacters
#include "subtitles/button_tags.h"

namespace mod_kit {

using subtitle_editor::Icon;
using subtitle_editor::IconButton;
using subtitle_editor::IconLabel;

namespace {

// The .po files' language codes (src/language/texts.cpp CodeOf) and the letter
// the disc's banks have for them ('U' = English, where the disc has none).
struct Language {
  const char* code;
  const char* name;
  char letter;
};
constexpr Language kLanguages[] = {
    {"en", "English", 'U'},      {"fr", "French", 'F'},   {"fr_CA", "French (Canada)", 'Z'},
    {"de", "German", 'G'},       {"it", "Italian", 'I'},  {"es", "Spanish", 'S'},
    {"nl", "Dutch", 'D'},        {"da", "Danish", 'A'},   {"fi", "Finnish", 'H'},
    {"nb", "Norwegian", 'N'},    {"sv", "Swedish", 'W'},  {"ru", "Russian", 'R'},
    {"pt_BR", "Portuguese (Brazil)", 'U'}, {"ar", "Arabic", 'U'},
};

// The game's button characters <-> {A}. One tag per character ({Spin} is two).
std::string Tagged(const std::string& text) {
  std::string out;
  for (const char16_t c : ToUtf16(text)) {
    const button_tags::Tag* tag = nullptr;
    for (const button_tags::Tag& t : button_tags::kTags) {
      if (t.glyphs.size() == 1 && t.glyphs[0] == c) tag = &t;
    }
    if (tag) ((out += '{') += tag->buttons) += '}';
    else out += ToUtf8(std::u16string_view(&c, 1));
  }
  return out;
}
std::string Untagged(const std::string& text) {
  std::string out;
  size_t done = 0;
  button_tags::ForEach(std::string_view(text), [&](size_t at, size_t length, const button_tags::Tag* tag) {
    if (!tag) return;
    out += text.substr(done, at - done) + ToUtf8(tag->glyphs);
    done = at + length;
  });
  return out + text.substr(done);
}

// "{0}" "{1}": what the port puts into its texts; a change must keep them.
std::string LostPlaceholders(const std::string& english, const std::string& text) {
  std::string lost;
  for (char n = '0'; n <= '9'; ++n) {
    const std::string mark = std::string("{") + n + "}";
    if (english.find(mark) != std::string::npos && text.find(mark) == std::string::npos) lost += " " + mark;
  }
  return lost;
}

std::string OneLine(std::string text) {
  std::replace(text.begin(), text.end(), '\n', ' ');
  return text;
}

}  // namespace

void TextPage::ModChanged() {
  loaded_ = false;
  dirty_ = false;
  selected_ = -1;
  only_mine_ = false;
}

void TextPage::LoadLanguage() {
  loaded_ = true;
  filter_dirty_ = true;
  const std::string where = selected_ >= 0 && selected_ < int(rows_.size()) ? rows_[size_t(selected_)].where : "";
  const std::string english = where.empty() ? "" : rows_[size_t(selected_)].english;
  rows_.clear();
  const Language& language = kLanguages[language_];
  // The port's files: the source tree's, or the installed game's.
  fs::path folder;
  std::error_code ec;
  for (const fs::path& at : {kit_.root / "languages", kit_.root / "program" / "languages", kit_.root / "source" / "languages"}) {
    if (folder.empty() && fs::is_regular_file(at / "template.pot", ec)) folder = at;
  }
  // The game's strings. Portuguese and Arabic aren't on the disc: the port's.
  PoFile added;
  if (!folder.empty()) added.Load(folder / "game" / (std::string(language.code) + ".po"));
  for (const auto& [key, languages] : kit_.disc.texts().strings) {
    const auto in_english = languages.find('U');
    const auto here = languages.find(language.letter);
    Row row;
    row.key = {key.first, std::to_string(key.second)};
    row.where = key.first + " " + row.key.second;
    if (in_english != languages.end()) row.english = Tagged(in_english->second);
    if (here != languages.end()) row.original = Tagged(here->second);
    if (const std::string* text = added.Find(row.key)) row.original = Tagged(*text);
    if (row.english.empty()) row.english = row.original;
    if (row.english.find_first_not_of(" \n\r") == std::string::npos) continue;
    rows_.push_back(std::move(row));
  }
  // The port's.
  if (!folder.empty()) {
    PoFile all, translated;
    all.Load(folder / "template.pot");
    translated.Load(folder / (std::string(language.code) + ".po"));
    for (const PoFile::Entry& e : all.entries()) {
      if (!e.entry || e.key.second.empty()) continue;
      Row row;
      row.key = e.key;
      row.where = "Port";
      row.english = Tagged(e.key.second);
      row.note = e.note;
      if (const std::string* text = translated.Find(e.key)) row.original = Tagged(*text);
      rows_.push_back(std::move(row));
    }
  }
  mine_.Load(kit_.mod->folder() / "text" / (std::string(language.code) + ".po"));
  selected_ = -1;
  for (size_t i = 0; i < rows_.size() && selected_ < 0 && !where.empty(); ++i) {
    if (rows_[i].where == where && rows_[i].english == english) selected_ = int(i);
  }
  if (selected_ >= 0) {
    const std::string* text = mine_.Find(rows_[size_t(selected_)].key);
    edit_ = text ? Tagged(*text) : "";
  }
}

void TextPage::Refilter() {
  filter_dirty_ = false;
  shown_.clear();
  // (Arabic is compared without its vowel marks: few people type them.)
  const auto searched = [](const std::string& t) { return Lower(arabic_text::WithoutMarks(t)); };
  const std::string needle = searched(search_);
  for (size_t i = 0; i < rows_.size(); ++i) {
    const Row& r = rows_[i];
    const std::string* text = mine_.Find(r.key);
    if (kind_ && (r.where == "Port") != (kind_ == 2)) continue;
    if (only_mine_ && !text) continue;
    if (!needle.empty() && Lower(r.english).find(needle) == std::string::npos &&
        searched(r.original).find(needle) == std::string::npos && Lower(r.where).find(needle) == std::string::npos &&
        !(text && searched(Tagged(*text)).find(needle) != std::string::npos)) {
      continue;
    }
    shown_.push_back(int(i));
  }
}

int TextPage::RowOf(const std::string& where) const {
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].where == where || (rows_[i].where == "Port" && "port " + rows_[i].english == where)) return int(i);
  }
  return -1;
}

void TextPage::SelectWhere(const std::string& where) {
  if (!loaded_) LoadLanguage();
  selected_ = RowOf(where);
  scroll_ = true;
  if (selected_ < 0) return;
  const std::string* text = mine_.Find(rows_[size_t(selected_)].key);
  edit_ = text ? Tagged(*text) : "";
}

bool TextPage::Set(const std::string& where, const std::string& text) {
  SelectWhere(where);
  if (selected_ < 0) return false;
  edit_ = text;
  dirty_ = true;
  Flush();
  return true;
}

// The box into the .po file. An empty box, or the original's own words = not
// changed: out of the mod.
void TextPage::Flush() {
  if (!dirty_ || !kit_.mod || selected_ < 0) return;
  dirty_ = false;
  const Row& r = rows_[size_t(selected_)];
  const std::string& was = r.original.empty() ? r.english : r.original;
  if (edit_.empty() || edit_ == was) mine_.Remove(r.key);
  else mine_.Set(r.key, Untagged(edit_));
  std::string error;
  const fs::path file = kit_.mod->folder() / "text" / (std::string(kLanguages[language_].code) + ".po");
  if (!mine_.Save(file, &error)) kit_.Say("NOT saved: " + error, true);
  else kit_.Say(std::to_string(mine_.size()) + " text(s) in " + Utf8(file.lexically_relative(kit_.root)));
}

void TextPage::Draw() {
  if (!kit_.disc.ready()) {
    ImGui::TextDisabled("Reading the game's files (only the first time)...");
    ImGui::ProgressBar(kit_.disc.progress(), ImVec2(ImGui::GetFontSize() * 24, 0));
    return;
  }
  if (!loaded_) LoadLanguage();
  if (dirty_ && SDL_GetTicks() - typed_at_ > 700) Flush();
  if (filter_dirty_) Refilter();
  const float font = ImGui::GetFontSize();
  const float bottom = font * 15;
  ImGui::BeginChild("texts", ImVec2(0, -bottom - ImGui::GetStyle().ItemSpacing.y), ImGuiChildFlags_AlwaysUseWindowPadding);
  ImGui::SetNextItemWidth(font * 11);
  if (ImGui::BeginCombo("##language", kLanguages[language_].name)) {
    for (int i = 0; i < int(std::size(kLanguages)); ++i) {
      if (ImGui::Selectable(kLanguages[i].name, i == language_) && i != language_) {
        Flush();
        language_ = i;
        LoadLanguage();
        Refilter();
      }
    }
    ImGui::EndCombo();
  }
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("Players see your texts when their game is in this language");
  ImGui::SameLine();
  IconLabel(Icon::kSearch);
  ImGui::SetNextItemWidth(font * 16);
  if (arabic_text::InputText("##search", "words, or a number", &search_)) filter_dirty_ = true;
  ImGui::SameLine();
  ImGui::SetNextItemWidth(font * 9);
  if (ImGui::Combo("##kind", &kind_, "Everything\0The game's\0The port's\0")) filter_dirty_ = true;
  ImGui::SameLine();
  if (ImGui::Checkbox(("In this mod (" + std::to_string(mine_.size()) + ")").c_str(), &only_mine_)) filter_dirty_ = true;
  ImGui::SameLine();
  ImGui::TextDisabled("%zu", shown_.size());

  if (ImGui::BeginTable("table", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_NoSavedSettings)) {
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Where", ImGuiTableColumnFlags_WidthFixed, font * 8);
    ImGui::TableSetupColumn("Original", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("In this mod", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(int(shown_.size()));
    int target = -1;
    if (scroll_) {
      const auto at = std::find(shown_.begin(), shown_.end(), selected_);
      if (at != shown_.end()) clipper.IncludeItemByIndex(target = int(at - shown_.begin()));
    }
    while (clipper.Step()) {
      for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
        const int index = shown_[size_t(n)];
        const Row& r = rows_[size_t(index)];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(index);
        if (ImGui::Selectable("##row", index == selected_, ImGuiSelectableFlags_SpanAllColumns) && index != selected_) {
          Flush();
          selected_ = index;
          const std::string* text = mine_.Find(r.key);
          edit_ = text ? Tagged(*text) : "";
        }
        if (n == target) {
          ImGui::SetScrollHereY(0.4f);
          scroll_ = false;
        }
        ImGui::PopID();
        ImGui::SameLine(0, 0);
        ImGui::TextDisabled("%s", r.where.c_str());
        ImGui::TableNextColumn();
        arabic_text::TextAnyLanguage(OneLine(r.original.empty() ? r.english : r.original), ImGui::GetContentRegionAvail().x);
        ImGui::TableNextColumn();
        if (const std::string* text = mine_.Find(r.key)) {
          ImGui::PushStyleColor(ImGuiCol_Text, kOrange);
          arabic_text::TextAnyLanguage(OneLine(Tagged(*text)), ImGui::GetContentRegionAvail().x);
          ImGui::PopStyleColor();
        }
      }
    }
    ImGui::EndTable();
  }
  ImGui::EndChild();
  ImGui::BeginChild("text", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
  DrawEditor();
  ImGui::EndChild();
}

void TextPage::DrawEditor() {
  if (selected_ < 0) {
    ImGui::TextDisabled("Pick a text above to change it.");
    return;
  }
  const Row& r = rows_[size_t(selected_)];
  const std::string& was = r.original.empty() ? r.english : r.original;
  const float font = ImGui::GetFontSize();
  const float half = (ImGui::GetContentRegionAvail().x - font) / 2;
  const float height = font * 7;
  ImGui::BeginGroup();
  ImGui::AlignTextToFramePadding();
  ImGui::TextDisabled("Original (%s)", r.where.c_str());
  std::string shown = was;  // (read only, but its words can be copied)
  arabic_text::InputTextMultiline("##original", &shown, ImVec2(half, height), ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_WordWrap);
  ImGui::EndGroup();
  ImGui::SameLine(0, font);
  ImGui::BeginGroup();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted("Yours");
  ImGui::SameLine();
  if (ImGui::SmallButton("Start from the original")) {
    edit_ = was;
  }
  ImGui::SameLine();
  ImGui::BeginDisabled(!mine_.Find(r.key));
  if (ImGui::SmallButton("Take out")) {
    edit_.clear();
    dirty_ = true;
    Flush();
    if (only_mine_) filter_dirty_ = true;
  }
  ImGui::EndDisabled();
  if (arabic_text::InputTextMultiline("##yours", &edit_, ImVec2(half, height), ImGuiInputTextFlags_WordWrap)) {
    dirty_ = true;
    typed_at_ = SDL_GetTicks();
  }
  ImGui::EndGroup();

  std::string problem;
  if (!edit_.empty()) {
    if (const std::string lost = LostPlaceholders(r.english, edit_); !lost.empty()) {
      problem = "Keep" + lost + ": the game puts something in there.";
    } else if (const std::string missing = subtitle_editor::MissingFontCharacters(Untagged(edit_));
               !missing.empty() && kLanguages[language_].letter != 'R' && std::string(kLanguages[language_].code) != "ar") {
      problem = "The game's font doesn't have: " + missing;
    } else if (std::count(edit_.begin(), edit_.end(), '\n') > std::count(was.begin(), was.end(), '\n')) {
      problem = "More lines than the original: there may be no room for them.";
    } else if (edit_.size() > was.size() * 3 / 2 + 8) {
      problem = "Much longer than the original: look at it in the game.";
    }
  }
  if (!problem.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
    ImGui::TextWrapped("%s", problem.c_str());
    ImGui::PopStyleColor();
  } else if (!r.note.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", r.note.c_str());
    ImGui::PopStyleColor();
  } else {
    ImGui::TextDisabled("Button pictures: {A} {B} {X} {Y} {LB} {RB} {LT} {RT} {LS} {RS} {Back} {Start}");
  }
}

}  // namespace mod_kit
