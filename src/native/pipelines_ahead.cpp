// pipelines_ahead.cpp -- see pipelines_ahead.h for what this is and why.
#include "pipelines_ahead.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <string>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <rex/logging.h>

namespace native {
namespace {

constexpr const char* kKeyVersion = "mind-over-recomp pipelines 1";  // the file's first line
constexpr size_t kMostLearned = 512;

constexpr std::string_view kShipped[] = {
#include "known_pipelines.inc"
    "",  // (never empty)
};

// 64 hex digits <-> 32 bytes.
bool Parse(std::string_view text, PipelinesAhead::Key& key) {
  if (text.size() != 64) return false;
  auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
  for (size_t i = 0; i < 32; ++i) {
    const int high = digit(text[2 * i]), low = digit(text[2 * i + 1]);
    if (high < 0 || low < 0) return false;
    key[i] = uint8_t(high << 4 | low);
  }
  return true;
}

std::string Text(const PipelinesAhead::Key& key) {
  std::string out;
  for (uint8_t b : key) {
    out += "0123456789abcdef"[b >> 4];
    out += "0123456789abcdef"[b & 15];
  }
  return out;
}

// Behind the game's own threads: this work can wait, a frame can't.
void LowerPriority() {
#if defined(_WIN32)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
  setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 10);
  pthread_setname_np(pthread_self(), "Pipelines Ahead");
#endif
}

}  // namespace

void PipelinesAhead::Start(Make make, const std::filesystem::path& file) {
  make_ = std::move(make);
  file_ = file;
  Key key;
  for (std::string_view line : kShipped) {
    if (Parse(line, key)) shipped_.insert(key);
  }
  std::ifstream in(file_);
  std::string line;
  if (in && std::getline(in, line) && line == kKeyVersion) {
    while (learned_.size() < kMostLearned && std::getline(in, line)) {
      if (Parse(line, key) && !shipped_.count(key) && learned_set_.insert(key).second) learned_.push_back(key);
    }
  }
  REXLOG_INFO("Pipelines ahead: {} known to the port, {} more met on this PC", shipped_.size(), learned_.size());
  thread_ = std::thread([this] { Run(); });
}

std::vector<VkPipeline> PipelinesAhead::Stop() {
  if (thread_.joinable()) {
    {
      std::lock_guard lock(mutex_);
      quit_ = true;
    }
    changed_.notify_all();
    thread_.join();
  }
  std::vector<VkPipeline> left;
  for (auto& [key, pipeline] : ready_) left.push_back(pipeline);
  ready_.clear();
  return left;
}

std::vector<PipelinesAhead::Key> PipelinesAhead::Stored() {
  // In the shipped file's own order (the order they were met in).
  std::vector<Key> out;
  Key key;
  for (std::string_view line : kShipped) {
    if (Parse(line, key)) out.push_back(key);
  }
  std::lock_guard lock(mutex_);
  out.insert(out.end(), learned_.begin(), learned_.end());
  return out;
}

void PipelinesAhead::Want(const std::vector<Key>& keys) {
  {
    std::lock_guard lock(mutex_);
    for (const Key& key : keys) {
      if (seen_.insert(key).second) queue_.push_back(key);
    }
  }
  changed_.notify_all();
}

bool PipelinesAhead::Take(const Key& key, VkPipeline& pipeline) {
  std::unique_lock lock(mutex_);
  changed_.wait(lock, [&] { return !making_ || now_ != key; });
  auto it = std::find_if(ready_.begin(), ready_.end(), [&](const auto& r) { return r.first == key; });
  if (it != ready_.end()) {
    pipeline = it->second;
    ready_.erase(it);
    return true;
  }
  // Not made: the caller does it now, so the thread needn't.
  seen_.insert(key);
  std::erase(queue_, key);
  return false;
}

void PipelinesAhead::Remember(const Key& stored) {
  {
    std::lock_guard lock(mutex_);
    if (shipped_.count(stored) || learned_.size() >= kMostLearned || !learned_set_.insert(stored).second) return;
    learned_.push_back(stored);
    dirty_ = true;
  }
  changed_.notify_all();
}

void PipelinesAhead::Save() {
  std::string text = std::string(kKeyVersion) + "\n";
  {
    std::lock_guard lock(mutex_);
    dirty_ = false;
    for (const Key& key : learned_) text += Text(key) + "\n";
  }
  // A new file, then a rename: a game closed in between leaves the old one.
  std::error_code error;
  std::filesystem::create_directories(file_.parent_path(), error);
  std::filesystem::path fresh = file_;
  fresh += ".new";
  {
    std::ofstream out(fresh, std::ios::binary);
    out << text;
    if (!out.flush()) return;  // (only a list: the next start goes without)
  }
  std::filesystem::rename(fresh, file_, error);
}

void PipelinesAhead::Run() {
  LowerPriority();
  std::unique_lock lock(mutex_);
  while (true) {
    changed_.wait(lock, [&] { return quit_ || dirty_ || !queue_.empty(); });
    if (quit_) break;
    if (queue_.empty()) {
      // New keys come in bunches: written 2 s later, together.
      changed_.wait_for(lock, std::chrono::seconds(2), [&] { return quit_ || !queue_.empty(); });
      if (quit_ || !queue_.empty()) continue;
      lock.unlock();
      Save();
      lock.lock();
      continue;
    }
    now_ = queue_.front();
    queue_.pop_front();
    making_ = true;
    lock.unlock();
    const auto start = std::chrono::steady_clock::now();
    const VkPipeline pipeline = make_(now_);  // (now_ only changes on this thread)
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    lock.lock();
    making_ = false;
    if (pipeline) ready_.push_back({now_, pipeline});
    ++made_;
    made_ms_ += ms;
    if (queue_.empty()) {
      REXLOG_INFO("Pipelines ahead: {} made in {:.0f} ms on their own thread", made_, made_ms_);
      made_ = 0;
      made_ms_ = 0;
    }
    changed_.notify_all();
  }
  const bool save = dirty_;
  lock.unlock();
  if (save) Save();
}

}  // namespace native
