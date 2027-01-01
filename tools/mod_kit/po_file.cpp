// =============================================================================
// tools/mod_kit/po_file.cpp -- see po_file.h
// =============================================================================
#include "po_file.h"

#include <algorithm>
#include <fstream>

#include "mod_project.h"

namespace mod_kit {
namespace {

// The part between the quotes, its \n \t \" \\ undone.
std::string Quoted(const std::string& line) {
  std::string out;
  const size_t open = line.find('"'), close = line.rfind('"');
  if (open == std::string::npos || close <= open) return out;
  for (size_t i = open + 1; i < close; ++i) {
    char c = line[i];
    if (c == '\\' && i + 1 < close) {
      const char e = line[++i];
      c = e == 'n' ? '\n' : e == 't' ? '\t' : e;
    }
    out += c;
  }
  return out;
}
std::string Quote(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c == '"' || c == '\\') (out += '\\') += c;
    else if (c != '\r') out += c;
  }
  return out + "\"";
}

bool Starts(const std::string& line, const char* word) { return line.rfind(word, 0) == 0; }

}  // namespace

bool PoFile::Load(const std::filesystem::path& path) {
  entries_.clear();
  index_.clear();
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  Entry now;
  bool has_text = false;
  std::string* field = nullptr;
  const auto finish = [&] {
    if (!now.lines.empty()) entries_.push_back(std::move(now));
    now = {};
    has_text = false;
    field = nullptr;
  };
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) {
      finish();
      continue;
    }
    // A new entry without a blank line before it.
    if (has_text && (line[0] == '#' || Starts(line, "msgctxt") || Starts(line, "msgid"))) finish();
    if (Starts(line, "#.")) now.note += (now.note.empty() ? "" : " ") + line.substr(std::min<size_t>(3, line.size()));
    if (Starts(line, "msgctxt")) field = &now.key.first;
    else if (Starts(line, "msgid_plural")) field = nullptr;
    else if (Starts(line, "msgid")) field = &now.key.second, now.entry = true;
    else if (Starts(line, "msgstr")) field = &now.text, has_text = true;
    if (field && line[0] != '#') *field += Quoted(line);
    now.lines.push_back(std::move(line));
  }
  finish();
  Index();
  return true;
}

void PoFile::Index() {
  index_.clear();
  for (size_t i = 0; i < entries_.size(); ++i) {
    if (entries_[i].entry && !entries_[i].key.second.empty()) index_[entries_[i].key] = i;
  }
}

const std::string* PoFile::Find(const Key& key) const {
  const auto it = index_.find(key);
  return it == index_.end() ? nullptr : &entries_[it->second].text;
}

void PoFile::Set(const Key& key, const std::string& text) {
  if (entries_.empty()) {  // a new file: the heading .po programs expect
    Entry head;
    head.lines = {"msgid \"\"", "msgstr \"\"", "\"MIME-Version: 1.0\\n\"",
                  "\"Content-Type: text/plain; charset=UTF-8\\n\"", "\"Content-Transfer-Encoding: 8bit\\n\""};
    head.entry = true;
    entries_.push_back(std::move(head));
  }
  const auto it = index_.find(key);
  if (it == index_.end()) {
    Entry e;
    e.entry = true;
    e.key = key;
    e.text = text;
    if (!key.first.empty()) e.lines.push_back("msgctxt " + Quote(key.first));
    e.lines.push_back("msgid " + Quote(key.second));
    e.lines.push_back("msgstr " + Quote(text));
    entries_.push_back(std::move(e));
    index_[key] = entries_.size() - 1;
    return;
  }
  Entry& e = entries_[it->second];
  e.text = text;
  // Its msgstr (the last thing in an entry, maybe over several lines) again.
  const auto from = std::find_if(e.lines.begin(), e.lines.end(), [](const auto& l) { return Starts(l, "msgstr"); });
  e.lines.erase(from, e.lines.end());
  e.lines.push_back("msgstr " + Quote(text));
}

void PoFile::Remove(const Key& key) {
  const auto it = index_.find(key);
  if (it == index_.end()) return;
  entries_.erase(entries_.begin() + ptrdiff_t(it->second));
  Index();
}

bool PoFile::Save(const std::filesystem::path& path, std::string* error) {
  if (index_.empty()) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec) *error = "can't remove " + Utf8(path);
    return !ec;
  }
  std::string out;
  for (const Entry& e : entries_) {
    if (!out.empty()) out += "\n";
    for (const std::string& line : e.lines) out += line + "\n";
  }
  return WriteFile(path, out.data(), out.size(), error);
}

}  // namespace mod_kit
