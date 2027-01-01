// =============================================================================
// tools/mod_kit/text_page.h -- the Text tab
// =============================================================================
//
// Every text of the game (its text banks) and of the port, in one list with
// search; the picked one is changed in the box below. Written to the mod's
// text/<language>.po, only the changed ones, as soon as the typing stops.
// Button pictures are shown and typed as {A}, {LB}... (subtitles/button_tags.h).
// =============================================================================
#pragma once

#include <string>
#include <vector>

#include "kit.h"
#include "po_file.h"

namespace mod_kit {

class TextPage {
 public:
  explicit TextPage(Kit& kit) : kit_(kit) {}

  void Draw();
  void ModChanged();
  void Flush();  // writes what was typed last
  bool busy() const { return dirty_; }

  // By code (tests): "frontend 32389" or "port Extras".
  bool Set(const std::string& where, const std::string& text);
  void SetSearch(const std::string& text) { search_ = text; filter_dirty_ = true; }
  void SelectWhere(const std::string& where);

 private:
  struct Row {
    PoFile::Key key;
    std::string where;     // "frontend 32389" / "Port"
    std::string english, original;  // original = in the picked language ("" = as English)
    std::string note;      // the port's hint for translators
  };
  void LoadLanguage();
  void Refilter();
  void DrawEditor();
  int RowOf(const std::string& where) const;

  Kit& kit_;
  int language_ = 0;
  bool loaded_ = false;
  std::vector<Row> rows_;
  std::vector<int> shown_;
  PoFile mine_;
  std::string search_;
  int kind_ = 0;  // 0 all, 1 the game's, 2 the port's
  bool only_mine_ = false, filter_dirty_ = true;
  int selected_ = -1;
  bool scroll_ = false;
  std::string edit_;  // the box
  bool dirty_ = false;
  uint64_t typed_at_ = 0;
};

}  // namespace mod_kit
