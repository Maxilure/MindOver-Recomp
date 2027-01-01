// =============================================================================
// tools/mod_kit/po_file.h -- reading and changing a .po file (texts)
// =============================================================================
//
// .po (gettext) is what the game reads its texts from (src/language/texts.h):
//   msgctxt "frontend"     where a text belongs ("" = left out)
//   msgid "32389"          which one: a string's number, or the English words
//   msgstr "New Game"      what to show
// Everything the kit doesn't change stays as it was written: comments, order,
// other people's flags.
// =============================================================================
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mod_kit {

class PoFile {
 public:
  using Key = std::pair<std::string, std::string>;  // (msgctxt, msgid)
  struct Entry {
    std::vector<std::string> lines;  // as in the file
    Key key;
    std::string text, note;  // note = the "#." comments (for translators)
    bool entry = false;      // else only comments
  };

  bool Load(const std::filesystem::path& path);  // false = no file (it's empty then)
  // The file, or no file when no text is left in it.
  bool Save(const std::filesystem::path& path, std::string* error);

  const std::string* Find(const Key& key) const;
  void Set(const Key& key, const std::string& text);
  void Remove(const Key& key);
  size_t size() const { return index_.size(); }  // without the heading
  const std::vector<Entry>& entries() const { return entries_; }

 private:
  void Index();
  std::vector<Entry> entries_;
  std::map<Key, size_t> index_;
};

}  // namespace mod_kit
