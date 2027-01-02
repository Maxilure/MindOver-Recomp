// =============================================================================
// tools/subtitle_editor/movie_archive.cpp -- see movie_archive.h
// =============================================================================
#include "movie_archive.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/channel_layout.h"
#include "libavutil/mem.h"
// FFmpeg 4.4's Bink audio decoders (binkaudio.c, compiled with the editor:
// not in the SDK's codec list, so used by pointer, not looked up by name).
extern AVCodec ff_binkaudio_rdft_decoder;
extern AVCodec ff_binkaudio_dct_decoder;
// FFmpeg 4.4's Bink video decoder (bink.c, also built with the editor).
extern AVCodec ff_bink_decoder;
#include "libavutil/frame.h"
int mor_bink_go_on_after(AVCodecContext* avctx, const AVFrame* picture);  // ffmpeg/bink.c
}

namespace subtitle_editor {
namespace {

uint32_t Be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint32_t Le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }

std::string Lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A Bink file's header (movie_archive.h).
struct BinkHeader {
  uint32_t tag = 0, frames = 0, fps_num = 0, fps_den = 0, tracks = 0;
  std::vector<uint16_t> rate, flags;
  std::vector<uint32_t> ids;
  std::vector<uint32_t> index;  // per frame: offset in the .bik (bit 0 cleared)
  std::vector<uint8_t> keyframe;  // per frame: bit 0 of its index entry
  uint32_t file_size = 0;
  uint32_t video_flags = 0;  // +36: the video decoder's "extradata"
  uint32_t width = 0, height = 0;
};

bool ReadHeader(std::ifstream& in, uint32_t base, BinkHeader* h, bool with_index) {
  uint8_t b[48] = {};
  in.seekg(base);
  if (!in.read(reinterpret_cast<char*>(b), 44) || std::memcmp(b, "BIK", 3) != 0) return false;
  h->tag = Le32(b);
  h->file_size = Le32(b + 4) + 8;
  h->frames = Le32(b + 8);
  h->fps_num = Le32(b + 28);
  h->fps_den = Le32(b + 32);
  h->tracks = Le32(b + 40);
  h->width = Le32(b + 20);
  h->height = Le32(b + 24);
  h->video_flags = Le32(b + 36);
  if (h->frames == 0 || h->frames > 1000000 || h->tracks > 256 || !h->fps_num || !h->fps_den) return false;
  if (b[3] == 'k') in.seekg(4, std::ios::cur);  // revision k: one more field
  std::vector<uint8_t> t(size_t(h->tracks) * 12);
  in.read(reinterpret_cast<char*>(t.data()), std::streamsize(t.size()));
  for (uint32_t i = 0; i < h->tracks; ++i) {
    h->rate.push_back(Le16(&t[h->tracks * 4 + i * 4]));
    h->flags.push_back(Le16(&t[h->tracks * 4 + i * 4 + 2]));
    h->ids.push_back(Le32(&t[h->tracks * 8 + i * 4]));
  }
  if (!with_index) return bool(in);
  std::vector<uint8_t> idx(size_t(h->frames) * 4);
  in.read(reinterpret_cast<char*>(idx.data()), std::streamsize(idx.size()));
  if (!in) return false;
  h->index.resize(h->frames);
  h->keyframe.resize(h->frames);
  for (uint32_t f = 0; f < h->frames; ++f) {
    const uint32_t v = Le32(&idx[f * 4]);
    h->index[f] = v & ~1u;
    h->keyframe[f] = uint8_t(v & 1u);
  }
  return true;
}

// One audio track being decoded to stereo float.
struct TrackDecoder {
  AVCodecContext* ctx = nullptr;
  AVPacket* packet = nullptr;
  AVFrame* frame = nullptr;
  std::vector<float> stereo;
  int channels = 1;
  ~TrackDecoder() {
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
  }
  bool Open(const BinkHeader& h, uint32_t track) {
    const bool dct = h.flags[track] & 0x1000;
    channels = (h.flags[track] & 0x2000) ? 2 : 1;
    ctx = avcodec_alloc_context3(dct ? &ff_binkaudio_dct_decoder : &ff_binkaudio_rdft_decoder);
    if (!ctx) return false;
    ctx->sample_rate = h.rate[track];
    ctx->channels = channels;
    ctx->channel_layout = channels == 2 ? AV_CH_LAYOUT_STEREO : AV_CH_LAYOUT_MONO;
    // The decoder reads the file's tag (its revision) from the extradata.
    ctx->extradata = static_cast<uint8_t*>(av_mallocz(4 + AV_INPUT_BUFFER_PADDING_SIZE));
    ctx->extradata_size = 4;
    std::memcpy(ctx->extradata, &h.tag, 4);  // little-endian like the file (x86 / ARM hosts)
    if (avcodec_open2(ctx, ctx->codec, nullptr) < 0) return false;
    packet = av_packet_alloc();
    frame = av_frame_alloc();
    return packet && frame;
  }
  void Feed(const uint8_t* data, size_t size) {
    if (av_new_packet(packet, int(size)) < 0) return;
    std::memcpy(packet->data, data, size);
    if (avcodec_send_packet(ctx, packet) < 0) {
      av_packet_unref(packet);
      return;
    }
    av_packet_unref(packet);
    while (avcodec_receive_frame(ctx, frame) == 0) {
      const int n = frame->nb_samples;
      const bool planar = av_sample_fmt_is_planar(AVSampleFormat(frame->format));
      for (int i = 0; i < n; ++i) {
        float l, r;
        if (planar) {
          l = reinterpret_cast<const float*>(frame->extended_data[0])[i];
          r = channels > 1 ? reinterpret_cast<const float*>(frame->extended_data[1])[i] : l;
        } else {
          const float* f = reinterpret_cast<const float*>(frame->extended_data[0]);
          l = f[i * channels];
          r = channels > 1 ? f[i * channels + 1] : l;
        }
        stereo.push_back(l);
        stereo.push_back(r);
      }
      av_frame_unref(frame);
    }
  }
};

}  // namespace

int MovieArchive::DialogueTrack(const std::string& voice) {
  static const std::pair<const char*, int> kTracks[] = {
      {"english", 1}, {"french", 4},   {"danish", 5},    {"dutch", 6},    {"german", 7},  {"italian", 8},
      {"finnish", 9}, {"norwegian", 10}, {"spanish", 11}, {"swedish", 12}, {"russian", 13}};
  for (const auto& [name, track] : kTracks) {
    if (voice == name) return track;
  }
  return -1;
}

size_t MovieArchive::Open(const std::filesystem::path& game_dir) {
  archives_.clear();
  clips_.clear();
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(game_dir, ec)) {
    const std::string stem = Lower(e.path().stem().string());
    if (Lower(e.path().extension().string()) == ".rcf" && stem.starts_with("movie")) archives_.push_back(e.path());
  }
  std::sort(archives_.begin(), archives_.end());
  for (size_t a = 0; a < archives_.size(); ++a) {
    std::ifstream in(archives_[a], std::ios::binary);
    uint8_t header[0x3C] = {};
    if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) ||
        std::memcmp(header, "ATG CORE CEMENT LIBRARY", 23) != 0) {
      continue;
    }
    // The RCF list (voice_archive.h): offsets in data order = the names' order.
    const uint32_t dir_off = Be32(header + 0x24), names_off = Be32(header + 0x2C);
    const uint32_t names_size = Be32(header + 0x30), count = Be32(header + 0x38);
    std::vector<uint8_t> dir(size_t(count) * 12), names(names_size);
    in.seekg(dir_off);
    in.read(reinterpret_cast<char*>(dir.data()), std::streamsize(dir.size()));
    in.seekg(names_off);
    in.read(reinterpret_cast<char*>(names.data()), std::streamsize(names.size()));
    std::vector<std::pair<uint32_t, uint32_t>> entries(count);
    for (uint32_t i = 0; i < count; ++i) entries[i] = {Be32(&dir[i * 12 + 4]), Be32(&dir[i * 12 + 8])};
    std::sort(entries.begin(), entries.end());
    size_t p = 8;
    for (uint32_t i = 0; i < count && p + 16 <= names.size(); ++i) {
      p += 12;
      const uint32_t length = Le32(&names[p]);
      p += 4;
      if (length == 0 || p + length > names.size()) break;
      std::string name(reinterpret_cast<const char*>(&names[p]), length - 1);
      p += length + 3;
      std::string file = name.substr(name.find_last_of("\\/") + 1);
      if (Lower(file).size() < 5 || !Lower(file).ends_with(".bik")) continue;
      file.resize(file.size() - 4);
      BinkHeader h;
      if (!ReadHeader(in, entries[i].first, &h, false)) {
        in.clear();
        continue;
      }
      Clip c;
      c.movie = file;
      c.file = file;
      c.name = archives_[a].filename().string() + ": " + file + ".bik";
      c.speaker = "cartoon";
      c.family = Family::kCartoon;
      c.offset = entries[i].first;
      c.size = entries[i].second;
      c.archive = uint16_t(a);
      c.streams = h.tracks;
      c.rate = h.fps_num;               // seconds() = end / rate = frames x den / num
      c.end = h.frames * h.fps_den;
      clips_.push_back(std::move(c));
    }
  }
  std::sort(clips_.begin(), clips_.end(), [](const Clip& x, const Clip& y) { return Lower(x.movie) < Lower(y.movie); });
  return clips_.size();
}

bool MovieArchive::Decode(const Clip& clip, const std::string& voice, Stems* out,
                          std::string* error) const {
  if (clip.archive >= archives_.size()) return false;
  std::ifstream in(archives_[clip.archive], std::ios::binary);
  BinkHeader h;
  if (!ReadHeader(in, clip.offset, &h, true)) {
    *error = "can't read the movie's header";
    return false;
  }
  // Which tracks: the voice's dialogue (by ID, else by number) and the
  // music and effects: front (0), LFE (2), back (3).
  const auto track_of = [&](uint32_t want) -> int {
    for (uint32_t i = 0; i < h.tracks; ++i) {
      if (h.ids[i] == want) return int(i);
    }
    return want < h.tracks ? int(want) : -1;
  };
  const int dialogue = track_of(uint32_t(std::max(0, DialogueTrack(voice))));
  if (DialogueTrack(voice) < 0 || dialogue < 0) {
    *error = "this movie has no " + voice + " dialogue track";
    return false;
  }
  std::vector<int> wanted = {dialogue};
  for (uint32_t t : {0u, 2u, 3u}) {
    if (const int k = track_of(t); k >= 0 && k != dialogue) wanted.push_back(k);
  }
  std::vector<std::unique_ptr<TrackDecoder>> dec(h.tracks);
  for (int t : wanted) {
    dec[size_t(t)] = std::make_unique<TrackDecoder>();
    if (!dec[size_t(t)]->Open(h, uint32_t(t))) {
      *error = "the Bink audio decoder didn't open";
      return false;
    }
  }
  // Every frame: the tracks' packets one after the other (movie_archive.h).
  std::vector<uint8_t> buf;
  for (uint32_t f = 0; f < h.frames; ++f) {
    in.seekg(std::streamoff(clip.offset) + h.index[f]);
    for (uint32_t t = 0; t < h.tracks; ++t) {
      uint8_t sz[4];
      if (!in.read(reinterpret_cast<char*>(sz), 4)) break;
      const uint32_t size = Le32(sz);
      if (size > (1u << 24)) break;
      if (dec[t] && size >= 4) {
        buf.resize(size);
        in.read(reinterpret_cast<char*>(buf.data()), size);
        dec[t]->Feed(buf.data(), size);
      } else {
        in.seekg(size, std::ios::cur);
      }
    }
  }
  // The parts. Only the dialogue is on at first (the subtitles follow it);
  // the music and effects at the game's balance (back pair x 0.707).
  out->rate = h.rate[size_t(dialogue)];
  out->parts.clear();
  out->parts.push_back({"Dialogue (" + voice + ")", 1.0f, true, std::move(dec[size_t(dialogue)]->stereo)});
  const char* names[] = {"Front (music + effects)", "", "Bass (LFE)", "Back (music + effects)"};
  for (size_t w = 1; w < wanted.size(); ++w) {
    const int t = wanted[w];
    if (h.rate[size_t(t)] != out->rate) continue;  // never seen; left out rather than resampled
    const int number = h.ids[size_t(t)] < 4 ? int(h.ids[size_t(t)]) : t;
    out->parts.push_back({number < 4 ? names[number] : "Track " + std::to_string(t), number == 3 ? 0.707f : 1.0f,
                          false, std::move(dec[size_t(t)]->stereo)});
  }
  return true;
}

// -----------------------------------------------------------------------------
// MovieVideo
// -----------------------------------------------------------------------------

namespace {

// One decoder going through one movie, frame after frame (one thread's).
struct FrameDecoder {
  std::ifstream in;
  BinkHeader h;
  uint32_t base = 0;
  AVCodecContext* ctx = nullptr;
  AVPacket* packet = nullptr;
  AVFrame* frame = nullptr;  // the last one decoded
  uint32_t next = 0;         // the frame read next

  ~FrameDecoder() {
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
  }

  bool Open(const std::filesystem::path& archive, uint32_t offset, std::string* error) {
    in.open(archive, std::ios::binary);
    if (!ReadHeader(in, offset, &h, true)) {
      *error = "can't read the movie's header";
      return false;
    }
    base = offset;
    ctx = avcodec_alloc_context3(&ff_bink_decoder);
    if (!ctx) return false;
    // What the decoder reads from the container (FFmpeg's bink demuxer): the
    // file's tag (its version letter in the top byte) and the 4 flag bytes.
    ctx->codec_tag = h.tag;
    ctx->width = int(h.width);
    ctx->height = int(h.height);
    ctx->extradata = static_cast<uint8_t*>(av_mallocz(4 + AV_INPUT_BUFFER_PADDING_SIZE));
    ctx->extradata_size = 4;
    std::memcpy(ctx->extradata, &h.video_flags, 4);  // little-endian like the file
    if (avcodec_open2(ctx, ctx->codec, nullptr) < 0) {
      *error = "the Bink video decoder didn't open";
      return false;
    }
    packet = av_packet_alloc();
    frame = av_frame_alloc();
    return packet && frame;
  }

  // The next frame -> `frame`.
  bool Step() {
    if (next >= h.index.size()) return false;
    const uint32_t f = next++;
    const uint32_t start = h.index[f];
    const uint32_t end = f + 1 < h.index.size() ? h.index[f + 1] : h.file_size;
    in.clear();
    in.seekg(std::streamoff(base) + start);
    // The audio packets first (each with its size), then the picture.
    uint32_t used = 0;
    for (uint32_t t = 0; t < h.tracks; ++t) {
      uint8_t sz[4];
      if (!in.read(reinterpret_cast<char*>(sz), 4)) return false;
      const uint32_t size = Le32(sz);
      used += 4 + size;
      in.seekg(size, std::ios::cur);
    }
    if (end <= start + used) return false;
    const uint32_t size = end - start - used;
    if (av_new_packet(packet, int(size)) < 0) return false;
    in.read(reinterpret_cast<char*>(packet->data), size);
    if (f == 0 || h.keyframe[f]) packet->flags |= AV_PKT_FLAG_KEY;
    const int sent = avcodec_send_packet(ctx, packet);
    av_packet_unref(packet);
    if (sent < 0) return false;
    av_frame_unref(frame);
    return avcodec_receive_frame(ctx, frame) >= 0;
  }

  // Goes on after frame `f`, whose picture is `kept` (null = from the start).
  bool GoOnAfter(uint32_t f, const AVFrame* kept) {
    avcodec_flush_buffers(ctx);
    if (!kept) {
      next = 0;
      return true;
    }
    if (mor_bink_go_on_after(ctx, kept) < 0) return false;
    next = f + 1;
    return true;
  }
};

// YUV 4:2:0 -> RGBA (BT.601, video range: the port's native renderer gets
// its matrix from the game at run time; this is close enough to judge
// subtitles against).
void ToRgba(const AVFrame* f, int width, int height, std::vector<uint8_t>* rgba) {
  rgba->resize(size_t(width) * size_t(height) * 4);
  for (int y = 0; y < height; ++y) {
    uint8_t* out = &(*rgba)[size_t(y) * size_t(width) * 4];
    const uint8_t* ry = f->data[0] + y * f->linesize[0];
    const uint8_t* ru = f->data[1] + (y / 2) * f->linesize[1];
    const uint8_t* rv = f->data[2] + (y / 2) * f->linesize[2];
    for (int x = 0; x < width; ++x) {
      const int c = (int(ry[x]) - 16) * 298;
      const int d = int(ru[x / 2]) - 128;
      const int e = int(rv[x / 2]) - 128;
      out[x * 4 + 0] = uint8_t(std::clamp((c + 409 * e + 128) >> 8, 0, 255));
      out[x * 4 + 1] = uint8_t(std::clamp((c - 100 * d - 208 * e + 128) >> 8, 0, 255));
      out[x * 4 + 2] = uint8_t(std::clamp((c + 516 * d + 128) >> 8, 0, 255));
      out[x * 4 + 3] = 255;
    }
  }
}

// How often a picture is kept (frames): as often as ~300 MB allow, every 10th at
// best. A jump decodes half of that on average, 4-5 ms each.
uint32_t KeepEvery(uint32_t frames, int width, int height) {
  const double each = double(width) * height * 1.5;
  return std::clamp(uint32_t(std::ceil(frames * each / 300e6)), 10u, 60u);
}

}  // namespace

struct MovieVideo::Work {
  FrameDecoder player, walker;
  std::thread play, walk;
  std::mutex mutex;  // everything below
  std::condition_variable wake;
  bool stop = false;
  uint32_t want = UINT32_MAX;            // the frame asked for
  uint32_t failed = UINT32_MAX;          // a frame that can't be decoded
  uint32_t ready = UINT32_MAX;           // the frame in `picture` (taken = UINT32_MAX)
  std::vector<uint8_t> picture;
  std::map<uint32_t, AVFrame*> kept;     // every keep_every-th frame's picture
  uint32_t keep_every = 60;
  uint32_t walked = 0;                   // the second thread's frame

  ~Work() {
    {
      std::lock_guard lock(mutex);
      stop = true;
    }
    wake.notify_all();
    if (play.joinable()) play.join();
    if (walk.joinable()) walk.join();
    for (auto& [f, picture] : kept) av_frame_free(&picture);
  }

  // The second thread: once through the movie.
  void Walk() {
    while (walker.Step()) {
      const uint32_t f = walker.next - 1;
      std::lock_guard lock(mutex);
      if (stop) return;
      walked = f;
      if (f % keep_every == 0) kept[f] = av_frame_clone(walker.frame);
    }
  }

  // The first: always the newest frame asked for.
  void Play(int width, int height) {
    std::vector<uint8_t> made;
    uint32_t last = UINT32_MAX;  // the frame given last
    for (;;) {
      uint32_t n;
      AVFrame* from = nullptr;
      uint32_t from_frame = 0;
      {
        std::unique_lock lock(mutex);
        wake.wait(lock, [&] { return stop || (want != UINT32_MAX && want != last); });
        if (stop) return;
        n = want;
        // Behind, or a kept picture is nearer than where we are: from there.
        const uint32_t at = player.next;  // (the next frame it would decode)
        auto it = kept.upper_bound(n);
        // (n itself kept: one before it will do, the decoder has to make n.)
        while (it != kept.begin() && std::prev(it)->first >= n) --it;
        const bool have = it != kept.begin();
        if (at > n || (have && std::prev(it)->first >= at)) {
          if (have) from = av_frame_clone(std::prev(it)->second), from_frame = std::prev(it)->first;
          else from_frame = UINT32_MAX;
        } else {
          from_frame = UINT32_MAX - 1;  // just go on
        }
      }
      bool ok = true;
      if (from_frame != UINT32_MAX - 1) {
        // A JUMP: the kept picture next to it is shown at once (at most a second
        // off), the exact one follows.
        if (from && n - from_frame > 2) {
          ToRgba(from, width, height, &made);
          std::lock_guard lock(mutex);
          picture.swap(made);
          ready = from_frame;
        }
        ok = player.GoOnAfter(from_frame, from);
      }
      av_frame_free(&from);
      while (ok && player.next <= n) {
        ok = player.Step();
        std::lock_guard lock(mutex);
        if (stop) return;
        // (A jump while this one is under way: start over with that.)
        if (want < player.next || want > n + 120) break;
      }
      if (!ok || player.next != n + 1) {
        if (!ok) {  // (not tried again until another is asked for)
          last = n;
          std::lock_guard lock(mutex);
          failed = n;
        }
        continue;
      }
      ToRgba(player.frame, width, height, &made);
      last = n;
      std::lock_guard lock(mutex);
      picture.swap(made);
      ready = n;
    }
  }
};

MovieVideo::MovieVideo() = default;
MovieVideo::~MovieVideo() { Close(); }

void MovieVideo::Close() {
  work_.reset();
  rgba_.clear();
  current_ = asked_ = UINT32_MAX;
  frames_ = 0;
}

bool MovieVideo::Open(const std::filesystem::path& archive, const Clip& clip, std::string* error) {
  Close();
  auto work = std::make_unique<Work>();
  if (!work->player.Open(archive, clip.offset, error) || !work->walker.Open(archive, clip.offset, error)) return false;
  const BinkHeader& h = work->player.h;
  frames_ = uint32_t(h.index.size());
  fps_ = double(h.fps_num) / double(h.fps_den);
  width_ = int(h.width);
  height_ = int(h.height);
  if (!frames_) return false;
  work->keep_every = KeepEvery(frames_, width_, height_);
  work_ = std::move(work);
  work_->walk = std::thread([w = work_.get()] { w->Walk(); });
  work_->play = std::thread([w = work_.get(), x = width_, y = height_] { w->Play(x, y); });
  return true;
}

bool MovieVideo::waiting() const {
  if (!work_ || current_ == asked_) return false;
  std::lock_guard lock(work_->mutex);
  return work_->failed != asked_;
}

uint32_t MovieVideo::walked() const {
  if (!work_) return 0;
  std::lock_guard lock(work_->mutex);
  return work_->walked;
}

const uint8_t* MovieVideo::Frame(uint32_t n) {
  if (!work_) return nullptr;
  n = std::min(n, frames_ - 1);
  std::lock_guard lock(work_->mutex);
  if (n != asked_) {
    asked_ = work_->want = n;
    work_->wake.notify_all();
  }
  if (work_->ready != UINT32_MAX) {
    rgba_.swap(work_->picture);
    current_ = work_->ready;
    work_->ready = UINT32_MAX;
  }
  return current_ == UINT32_MAX ? nullptr : rgba_.data();
}

}  // namespace subtitle_editor
