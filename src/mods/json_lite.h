// =============================================================================
// mods/json_lite.h -- a small JSON reader (a .glb model's description is JSON)
// =============================================================================
// Reads a whole text into a tree of values; no writing, no extensions. A
// mistake anywhere = no tree. Missing keys and wrong kinds answer with the
// default asked for, so the caller checks what matters and nothing else.
// =============================================================================
#pragma once

#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace json_lite {

struct Value {
  enum Kind { kNull, kBool, kNumber, kString, kArray, kObject } kind = kNull;
  double number = 0;
  std::string text;
  std::vector<Value> items;
  std::map<std::string, Value> fields;

  const Value& operator[](const std::string& key) const {
    static const Value none;
    const auto it = fields.find(key);
    return it == fields.end() ? none : it->second;
  }
  const Value& operator[](size_t i) const {
    static const Value none;
    return i < items.size() ? items[i] : none;
  }
  explicit operator bool() const { return kind != kNull; }
  double Num(double otherwise = 0) const { return kind == kNumber || kind == kBool ? number : otherwise; }
  int Int(int otherwise = -1) const { return kind == kNumber && number > -2e9 && number < 2e9 ? int(number) : otherwise; }
};

class Reader {
 public:
  static bool Read(std::string_view text, Value* out) {
    Reader r(text);
    if (!r.One(out, 0)) return false;
    r.Space();
    return r.at_ == text.size();
  }

 private:
  explicit Reader(std::string_view text) : s_(text) {}
  void Space() {
    while (at_ < s_.size() && (s_[at_] == ' ' || s_[at_] == '\n' || s_[at_] == '\t' || s_[at_] == '\r')) ++at_;
  }
  bool Take(char c) {
    Space();
    if (at_ >= s_.size() || s_[at_] != c) return false;
    ++at_;
    return true;
  }
  bool Word(std::string_view w) {
    if (s_.substr(at_, w.size()) != w) return false;
    at_ += w.size();
    return true;
  }
  bool Text(std::string* out) {
    if (!Take('"')) return false;
    while (at_ < s_.size() && s_[at_] != '"') {
      char c = s_[at_++];
      if (c == '\\' && at_ < s_.size()) {
        c = s_[at_++];
        if (c == 'u') {  // names only: letters outside ASCII become '?'
          if (at_ + 4 > s_.size()) return false;
          const long v = std::strtol(std::string(s_.substr(at_, 4)).c_str(), nullptr, 16);
          at_ += 4;
          c = v < 128 ? char(v) : '?';
        } else {
          c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
        }
      }
      *out += c;
    }
    return at_ < s_.size() && s_[at_++] == '"';
  }
  bool One(Value* v, int depth) {
    if (depth > 64) return false;
    Space();
    if (at_ >= s_.size()) return false;
    const char c = s_[at_];
    if (c == '{') {
      ++at_;
      v->kind = Value::kObject;
      if (Take('}')) return true;
      do {
        std::string key;
        if (!Text(&key) || !Take(':') || !One(&v->fields[key], depth + 1)) return false;
      } while (Take(','));
      return Take('}');
    }
    if (c == '[') {
      ++at_;
      v->kind = Value::kArray;
      if (Take(']')) return true;
      do {
        v->items.emplace_back();
        if (!One(&v->items.back(), depth + 1)) return false;
      } while (Take(','));
      return Take(']');
    }
    if (c == '"') {
      v->kind = Value::kString;
      return Text(&v->text);
    }
    if (Word("null")) return true;
    if (Word("true")) {
      v->kind = Value::kBool;
      v->number = 1;
      return true;
    }
    if (Word("false")) {
      v->kind = Value::kBool;
      return true;
    }
    size_t end = at_;
    while (end < s_.size() && std::string_view("+-0123456789.eE").find(s_[end]) != std::string_view::npos) ++end;
    if (end == at_) return false;
    v->kind = Value::kNumber;
    v->number = std::strtod(std::string(s_.substr(at_, end - at_)).c_str(), nullptr);
    at_ = end;
    return true;
  }

  std::string_view s_;
  size_t at_ = 0;
};

}  // namespace json_lite
