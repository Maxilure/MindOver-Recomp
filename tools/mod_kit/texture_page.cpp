// =============================================================================
// tools/mod_kit/texture_page.cpp -- see texture_page.h
// =============================================================================
#include "texture_page.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <set>

#include "icons.h"
#include "png_writer.h"

namespace mod_kit {

using subtitle_editor::Icon;
using subtitle_editor::IconButton;
using subtitle_editor::IconLabel;

namespace {

constexpr uint32_t kThumb = 160;   // pixels of a small picture
constexpr uint32_t kLarge = 1024;  // and of the picked one

// Behind see-through pictures: a grey checkerboard.
void Checkerboard(ImDrawList* dl, ImVec2 a, ImVec2 b, float cell) {
  dl->AddRectFilled(a, b, IM_COL32(70, 72, 80, 255));
  dl->PushClipRect(a, b, true);
  for (int y = 0; a.y + float(y) * cell < b.y; ++y) {
    for (int x = y % 2; a.x + float(x) * cell < b.x; x += 2) {
      const ImVec2 p(a.x + float(x) * cell, a.y + float(y) * cell);
      dl->AddRectFilled(p, ImVec2(p.x + cell, p.y + cell), IM_COL32(94, 96, 106, 255));
    }
  }
  dl->PopClipRect();
}

// The picture inside a box, its proportions kept.
void Fit(const PictureLoader::Shown& s, ImVec2 at, ImVec2 box, ImVec2* a, ImVec2* b) {
  const float scale = std::min(box.x / float(s.width), box.y / float(s.height));
  const ImVec2 size(float(s.width) * scale, float(s.height) * scale);
  *a = ImVec2(std::floor(at.x + (box.x - size.x) / 2), std::floor(at.y + (box.y - size.y) / 2));
  *b = ImVec2(a->x + size.x, a->y + size.y);
}

// Where it's used: "package/L1/x.p3d" -> "Level 1", the others together.
std::string Places(const DiscTexture& t) {
  std::set<std::string> levels;
  size_t others = 0;
  for (const std::string& p : t.packages) {
    const size_t l = p.find("/L");
    const size_t end = l == std::string::npos ? l : p.find('/', l + 1);
    if (end != std::string::npos && end > l + 2 && std::isdigit(static_cast<unsigned char>(p[l + 2]))) {
      levels.insert(p.substr(l + 2, end - l - 2));
    } else {
      ++others;
    }
  }
  std::string out;
  for (const std::string& l : levels) out += (out.empty() ? "levels " : ", ") + l;
  if (levels.size() == 1) out.replace(0, 6, "level");
  if (others) out += (out.empty() ? "" : " and ") + std::to_string(others) + (others == 1 ? " shared file" : " shared files");
  return out;
}

std::string FileUrl(const std::filesystem::path& path) {
  std::string url = "file://";
  const std::string text = Utf8(path);
  if (text.empty() || text[0] != '/') url += '/';  // Windows: file:///C:/...
  static const char* hex = "0123456789ABCDEF";
  for (const char c : text) {
    const uint8_t b = uint8_t(c);
    if (std::isalnum(b) || c == '/' || c == '-' || c == '_' || c == '.' || c == ':' || c == '~') url += c;
    else ((url += '%') += hex[b >> 4]) += hex[b & 15];
  }
  return url;
}

}  // namespace

TexturePage::TexturePage(Kit& kit) : kit_(kit), loader_(kit.renderer) {}

void TexturePage::ModChanged() {
  files_.clear();
  unknown_.clear();
  scanned_at_ = 0;
  only_mine_ = false;
  filter_dirty_ = true;
}

void TexturePage::SetSearch(const std::string& text) {
  search_ = text;
  filter_dirty_ = true;
}

void TexturePage::Rescan() {
  scanned_at_ = SDL_GetTicks();
  if (!kit_.mod || !kit_.disc.ready()) return;
  std::map<int, ModFile> now;
  std::vector<std::string> unknown;
  std::error_code ec;
  const fs::path folder = kit_.mod->folder() / "textures";
  for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (!it->is_regular_file(file_ec)) continue;
    const std::string name = Utf8(it->path().filename());
    if (Lower(name).ends_with(".saving") || name[0] == '.') continue;
    const std::vector<int> matches = Lower(name).ends_with(".png") ? kit_.disc.Match(name) : std::vector<int>{};
    if (matches.empty()) unknown.push_back(name);
    const std::string stamp = std::to_string(it->file_size(file_ec)) + "." +
                              std::to_string(it->last_write_time(file_ec).time_since_epoch().count());
    for (const int i : matches) {
      // A name with an id beats one without, as in the game.
      const auto have = now.find(i);
      if (have != now.end() && Utf8(have->second.path.filename()).find('@') != std::string::npos) continue;
      now[i] = {it->path(), stamp};
    }
  }
  const bool same = now.size() == files_.size() &&
                    std::equal(now.begin(), now.end(), files_.begin(),
                               [](const auto& a, const auto& b) { return a.first == b.first; });
  if (!same) filter_dirty_ = true;
  files_ = std::move(now);
  unknown_ = std::move(unknown);
}

void TexturePage::Refilter() {
  filter_dirty_ = false;
  shown_.clear();
  const std::string needle = Lower(search_);
  const auto& all = kit_.disc.textures();
  for (size_t i = 0; i < all.size(); ++i) {
    const DiscTexture& t = all[i];
    if (kind_ && t.sprite != (kind_ == 2)) continue;
    if (only_mine_ && !files_.contains(int(i))) continue;
    if (!needle.empty() && Lower(t.name).find(needle) == std::string::npos && t.id.find(needle) != 0 &&
        std::none_of(t.packages.begin(), t.packages.end(),
                     [&](const std::string& p) { return Lower(p).find(needle) != std::string::npos; })) {
      continue;
    }
    shown_.push_back(int(i));
  }
}

int TexturePage::IndexOf(const std::string& name) const {
  const std::vector<int> m = kit_.disc.Match(name);
  return m.empty() ? -1 : m[0];
}

const PictureLoader::Shown* TexturePage::Original(int index, uint32_t side) {
  return loader_.Get("o" + std::to_string(index) + "/" + std::to_string(side), side,
                     [this, index](game_pictures::Picture* p) {
                       const DiscTexture& t = kit_.disc.textures()[size_t(index)];
                       if (!kit_.disc.Load(t, p)) return false;
                       // (Data without see-through parts can have anything in alpha.)
                       if (!t.alpha) {
                         for (size_t i = 3; i < p->rgba.size(); i += 4) p->rgba[i] = 255;
                       }
                       return true;
                     });
}

const PictureLoader::Shown* TexturePage::Mine(int index, uint32_t side) {
  const auto it = files_.find(index);
  if (it == files_.end()) return nullptr;
  const DiscTexture& t = kit_.disc.textures()[size_t(index)];
  return loader_.Get("m" + Utf8(it->second.path) + it->second.stamp + "/" + std::to_string(side), side,
                     [path = it->second.path, alpha = t.alpha](game_pictures::Picture* p) {
                       Bytes png;
                       std::string error;
                       if (!ReadFile(path, &png) || !game_pictures::DecodePng(png, p, &error)) return false;
                       if (!alpha) {
                         for (size_t i = 3; i < p->rgba.size(); i += 4) p->rgba[i] = 255;
                       }
                       return true;
                     });
}

// ---- what the buttons do ----------------------------------------------------

bool TexturePage::Replace(int index, const std::filesystem::path& png) {
  if (!kit_.mod || index < 0) return false;
  const DiscTexture& t = kit_.disc.textures()[size_t(index)];
  Bytes bytes;
  game_pictures::Picture picture;
  std::string error;
  if (!ReadFile(png, &bytes)) {
    kit_.Say("Can't read " + Utf8(png), true);
    return false;
  }
  if (!game_pictures::DecodePng(bytes, &picture, &error)) {
    kit_.Say(Utf8(png.filename()) + " " + error, true);
    return false;
  }
  fs::path target = kit_.mod->folder() / "textures" / FromUtf8(t.FileName());
  std::error_code ec;
  if (const auto have = files_.find(index); have != files_.end()) {
    // The same place again if the file is only for this texture (sub-folders stay).
    if (kit_.disc.Match(Utf8(have->second.path.filename())).size() == 1) target = have->second.path;
    if (fs::equivalent(png, target, ec)) return true;  // it is the mod's own file
  }
  if (fs::exists(target, ec) && !kit_.mod->Keep(target, &error)) {
    kit_.Say("Not replaced: " + error, true);
    return false;
  }
  if (!WriteFile(target, bytes.data(), bytes.size(), &error)) {
    kit_.Say("Not replaced: " + error, true);
    return false;
  }
  Rescan();
  kit_.Say(t.name + " is replaced" +
           (picture.width != t.width || picture.height != t.height
                ? " (your " + std::to_string(picture.width) + " x " + std::to_string(picture.height) +
                      " becomes " + std::to_string(t.width) + " x " + std::to_string(t.height) + " in the game)"
                : std::string()));
  return true;
}

bool TexturePage::EditCopy(int index, bool open) {
  if (!kit_.mod || index < 0) return false;
  if (!files_.contains(index)) {
    const DiscTexture& t = kit_.disc.textures()[size_t(index)];
    game_pictures::Picture p;
    std::string error = "the original can't be read";
    if (!kit_.disc.Load(t, &p)) {
      kit_.Say("No copy made: " + error, true);
      return false;
    }
    const std::vector<uint8_t> png = EncodePng(p.rgba.data(), p.width, p.height, size_t(p.width) * 4, t.alpha);
    if (!WriteFile(kit_.mod->folder() / "textures" / FromUtf8(t.FileName()), png.data(), png.size(), &error)) {
      kit_.Say("No copy made: " + error, true);
      return false;
    }
    Rescan();
  }
  const auto it = files_.find(index);
  if (it == files_.end()) return false;
  if (open && !SDL_OpenURL(FileUrl(it->second.path).c_str())) {
    kit_.Say("No program opened it. The picture is " + Utf8(it->second.path), true);
    return false;
  }
  kit_.Say("Save it in the picture program and it shows here. Until it's changed, Export leaves it out.");
  return true;
}

void TexturePage::TakeOut(int index) {
  const auto it = files_.find(index);
  if (!kit_.mod || it == files_.end()) return;
  std::string error;
  if (!kit_.mod->Keep(it->second.path, &error)) {
    kit_.Say(error, true);
    return;
  }
  kit_.Say("Taken out (your picture is kept in user/mod-kit/replaced).");
  Rescan();
}

void TexturePage::Dropped(const std::string& file) {
  if (!kit_.mod || !kit_.disc.ready()) return;
  const fs::path path = FromUtf8(file);
  if (Lower(file).ends_with(".png")) {
    const std::vector<int> m = kit_.disc.Match(Utf8(path.filename()));
    // Its name says which one; else it's for the picked one.
    if (m.size() == 1) {
      selected_ = m[0];
      scroll_ = true;
    } else if (selected_ < 0 || (!m.empty() && std::find(m.begin(), m.end(), selected_) == m.end())) {
      kit_.Say(m.empty() ? "Pick the texture first, then drop the picture on it."
                         : "Several textures have that name: pick the one you mean, then drop it again.", true);
      return;
    }
    Replace(selected_, path);
  } else {
    kit_.Say("Only .png pictures can be used.", true);
  }
}

void SDLCALL TexturePage::OnPicked(void* self, const char* const* files, int) {
  auto* page = static_cast<TexturePage*>(self);
  if (!files || !files[0]) return;  // cancelled
  std::lock_guard lock(page->picked_mutex_);
  page->picked_ = files[0];
}

void TexturePage::TakePicked() {
  std::string file;
  {
    std::lock_guard lock(picked_mutex_);
    file.swap(picked_);
  }
  if (file.empty() || picked_for_ < 0) return;
  if (picked_what_ == kUse) {
    Replace(picked_for_, FromUtf8(file));
    return;
  }
  if (!Lower(file).ends_with(".png")) file += ".png";
  const DiscTexture& t = kit_.disc.textures()[size_t(picked_for_)];
  game_pictures::Picture p;
  std::string error = "the original can't be read";
  bool good = kit_.disc.Load(t, &p);
  if (good) {
    const std::vector<uint8_t> png = EncodePng(p.rgba.data(), p.width, p.height, size_t(p.width) * 4, t.alpha);
    good = WriteFile(FromUtf8(file), png.data(), png.size(), &error);
  }
  kit_.Say(good ? "Saved " + file : "Not saved: " + error, !good);
}

// ---- drawing ----------------------------------------------------------------

void TexturePage::Draw() {
  loader_.Update();
  if (!kit_.disc.ready()) {
    ImGui::TextDisabled("Reading the game's files (only the first time)...");
    ImGui::ProgressBar(kit_.disc.progress(), ImVec2(ImGui::GetFontSize() * 24, 0));
    return;
  }
  if (!kit_.disc.error().empty()) {
    ImGui::TextWrapped("The game's files can't be read: %s", kit_.disc.error().c_str());
    return;
  }
  if (SDL_GetTicks() - scanned_at_ > 1000 || !scanned_at_) Rescan();
  TakePicked();
  if (filter_dirty_) Refilter();
  const float font = ImGui::GetFontSize();
  const float details = std::clamp(ImGui::GetContentRegionAvail().x * 0.38f, font * 22, font * 40);
  ImGui::BeginChild("textures", ImVec2(-details - ImGui::GetStyle().ItemSpacing.x, 0),
                    ImGuiChildFlags_AlwaysUseWindowPadding);
  DrawList();
  ImGui::EndChild();
  ImGui::SameLine();
  ImGui::BeginChild("texture", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
  DrawDetails();
  ImGui::EndChild();
}

void TexturePage::DrawList() {
  const float font = ImGui::GetFontSize();
  IconLabel(Icon::kSearch);
  ImGui::SetNextItemWidth(font * 14);
  if (ImGui::InputTextWithHint("##search", "name, level (L1), id", &search_)) filter_dirty_ = true;
  ImGui::SameLine();
  ImGui::SetNextItemWidth(font * 11);
  if (ImGui::Combo("##kind", &kind_, "Everything\0World, characters\0Menus and HUD\0")) filter_dirty_ = true;
  const std::string mine = "In this mod (" + std::to_string(files_.size()) + ")";
  // Beside them if there's room, else a row of its own.
  ImGui::SameLine();
  if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(mine.c_str()).x + font * 5.5f) ImGui::NewLine();
  if (ImGui::Checkbox(mine.c_str(), &only_mine_)) filter_dirty_ = true;
  ImGui::SameLine();
  ImGui::TextDisabled("%zu", shown_.size());
  if (!unknown_.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
    ImGui::TextWrapped("%zu file(s) in the mod's textures folder match no texture of the game: %s%s", unknown_.size(),
                       unknown_[0].c_str(), unknown_.size() > 1 ? ", ..." : "");
    ImGui::PopStyleColor();
  }

  ImGui::BeginChild("grid", ImVec2(0, 0));
  const float cell = font * 7.2f, picture = cell - font * 0.8f, line = picture + font * 1.7f;
  const int columns = std::max(1, int(ImGui::GetContentRegionAvail().x / cell));
  const int rows = (int(shown_.size()) + columns - 1) / columns;
  if (shown_.empty()) {
    ImGui::TextDisabled(only_mine_ ? "Nothing replaced yet. Pick a texture and give it another picture."
                                   : "No texture like that.");
  }
  if (scroll_ && selected_ >= 0) {
    const auto at = std::find(shown_.begin(), shown_.end(), selected_);
    if (at != shown_.end()) {
      ImGui::SetScrollY(std::max(0.0f, float((at - shown_.begin()) / columns) * line - ImGui::GetWindowHeight() * 0.4f));
    }
    scroll_ = false;
  }
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
  ImGuiListClipper clipper;
  clipper.Begin(rows, line);
  while (clipper.Step()) {
    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
      for (int column = 0; column < columns; ++column) {
        const size_t n = size_t(row) * size_t(columns) + size_t(column);
        if (n >= shown_.size()) break;
        const int index = shown_[n];
        const DiscTexture& t = kit_.disc.textures()[size_t(index)];
        const bool mine_has = files_.contains(index);
        if (column) ImGui::SameLine();
        ImGui::PushID(index);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##t", ImVec2(cell, line))) selected_ = index;
        const bool hovered = ImGui::IsItemHovered();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
          ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8, 4));
          ImGui::SetTooltip("%s\n%u x %u, %s", t.name.c_str(), t.width, t.height, Places(t).c_str());
          ImGui::PopStyleVar();
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 a(p.x + font * 0.4f, p.y + font * 0.3f), b(a.x + picture, a.y + picture);
        if (index == selected_ || hovered) {
          dl->AddRectFilled(ImVec2(a.x - font * 0.25f, a.y - font * 0.25f),
                            ImVec2(b.x + font * 0.25f, p.y + line - font * 0.1f),
                            index == selected_ ? ImGui::GetColorU32(ImGuiCol_Header) : ImGui::GetColorU32(ImGuiCol_HeaderHovered),
                            6);
        }
        const PictureLoader::Shown* s = mine_has ? Mine(index, kThumb) : Original(index, kThumb);
        if (s && s->texture) {
          ImVec2 from, to;
          Fit(*s, a, ImVec2(picture, picture), &from, &to);
          if (t.alpha) Checkerboard(dl, from, to, font * 0.5f);
          dl->AddImage(ImTextureID(intptr_t(s->texture)), from, to);
        } else {
          dl->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_Border), 4);
          if (s) dl->AddText(ImVec2(a.x + font * 0.4f, a.y + font * 0.4f), kWarn, "unreadable");
        }
        if (mine_has) dl->AddCircleFilled(ImVec2(b.x - font * 0.35f, a.y + font * 0.35f), font * 0.32f, kOrange);
        const std::string name = game_pictures::WithoutExtension(t.name);
        ImGui::RenderTextEllipsis(dl, ImVec2(a.x, b.y + font * 0.15f), ImVec2(b.x, p.y + line), b.x, name.c_str(),
                                  nullptr, nullptr);
        ImGui::PopID();
      }
    }
  }
  ImGui::PopStyleVar();
  ImGui::EndChild();
}

void TexturePage::DrawPicture(const PictureLoader::Shown* s, float width, float height) {
  const ImVec2 at = ImGui::GetCursorScreenPos();
  ImGui::Dummy(ImVec2(width, height));
  ImDrawList* dl = ImGui::GetWindowDrawList();
  if (!s || !s->texture) {
    dl->AddRect(at, ImVec2(at.x + width, at.y + height), ImGui::GetColorU32(ImGuiCol_Border), 6);
    if (s) dl->AddText(ImVec2(at.x + 12, at.y + 10), kWarn, "This picture can't be read.");
    return;
  }
  ImVec2 a, b;
  Fit(*s, at, ImVec2(width, height), &a, &b);
  Checkerboard(dl, a, b, ImGui::GetFontSize() * 0.6f);
  dl->AddImage(ImTextureID(intptr_t(s->texture)), a, b);
}

void TexturePage::DrawDetails() {
  if (selected_ < 0) {
    ImGui::TextWrapped("Pick a texture on the left. You can also drop .png files on this window: a file named like a "
                       "texture replaces it.");
    return;
  }
  const DiscTexture& t = kit_.disc.textures()[size_t(selected_)];
  const float font = ImGui::GetFontSize();
  const auto mine = files_.find(selected_);
  const bool has = mine != files_.end();
  ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
  ImGui::TextWrapped("%s", t.name.c_str());
  ImGui::PopFont();
  ImGui::TextDisabled("%s, %u x %u", t.sprite ? "Menu or HUD picture" : "World or character texture", t.width, t.height);
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
  ImGui::TextWrapped("Used in %s", Places(t).c_str());
  ImGui::PopStyleColor();
  ImGui::Spacing();

  if (IconButton("use", Icon::kAdd, "Any size works; the game shows it at the original's size", "Use a picture...", !has)) {
    static const SDL_DialogFileFilter kPng[] = {{"PNG pictures", "png"}};
    picked_for_ = selected_;
    picked_what_ = kUse;
    SDL_ShowOpenFileDialog(OnPicked, this, kit_.window, kPng, 1, nullptr, false);
  }
  ImGui::SameLine();
  if (IconButton("edit", Icon::kPreview, "Opens it in your picture program; save there and it's in the mod",
                 has ? "Edit" : "Edit a copy")) {
    EditCopy(selected_, true);
  }
  ImGui::SameLine();
  if (IconButton("menu", Icon::kMenu, "More")) ImGui::OpenPopup("more");
  if (ImGui::BeginPopup("more")) {
    if (ImGui::MenuItem("Save the original as...")) {
      static const SDL_DialogFileFilter kPng[] = {{"PNG pictures", "png"}};
      static std::string name;
      name = Utf8(kit_.root / "user" / "mod-kit" / FromUtf8(t.FileName()));
      std::error_code ec;
      fs::create_directories(kit_.root / "user" / "mod-kit", ec);
      picked_for_ = selected_;
      picked_what_ = kSaveOriginal;
      SDL_ShowSaveFileDialog(OnPicked, this, kit_.window, kPng, 1, name.c_str());
    }
    if (ImGui::MenuItem("Copy the file name")) ImGui::SetClipboardText(t.FileName().c_str());
    ImGui::Separator();
    if (ImGui::MenuItem("Take out of the mod", nullptr, false, has)) TakeOut(selected_);
    ImGui::EndPopup();
  }

  // What to know about this one.
  const PictureLoader::Shown* my = has ? Mine(selected_, kLarge) : nullptr;
  const auto note = [](ImU32 colour, const std::string& words) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::TextWrapped("%s", words.c_str());
    ImGui::PopStyleColor();
  };
  const ImU32 grey = ImGui::GetColorU32(ImGuiCol_TextDisabled);
  if (!t.alpha) note(grey, "No see-through parts: the original has none.");
  if (t.few_colours) note(grey, "The game keeps this one in 256 colours: soft gradients can show steps.");
  if (t.shared_name) note(grey, "Other textures have the same name. This changes only this one.");
  if (has && kit_.disc.Match(Utf8(mine->second.path.filename())).size() > 1) {
    note(kWarn, "Your file has no id in its name, so it replaces every texture of this name.");
  }
  if (my && my->texture && std::abs(float(my->width) / float(my->height) - float(t.width) / float(t.height)) >
                               0.02f * float(t.width) / float(t.height)) {
    note(kWarn, "Your picture has other proportions (" + std::to_string(my->width) + " x " +
                    std::to_string(my->height) + "): it will be stretched.");
  }
  ImGui::Spacing();

  const float width = ImGui::GetContentRegionAvail().x;
  const float room = ImGui::GetContentRegionAvail().y - font * (has ? 4.0f : 2.0f);
  const float shape = float(t.height) / float(t.width) * width;
  const float height = std::max(font * 5, std::min(shape, has ? room / 2 : room));
  if (has) {
    ImGui::TextUnformatted("In this mod");
    DrawPicture(my, width, height);
  }
  ImGui::TextDisabled("Original");
  DrawPicture(Original(selected_, kLarge), width, height);
}

}  // namespace mod_kit
