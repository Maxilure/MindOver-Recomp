// =============================================================================
// update.cpp -- see update.h
// =============================================================================
#include "update.h"
#include "texts.h"

#include "sha256.h"
#include "install.h"
#include "platform.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;
using task_runner::Command;

namespace update {
namespace {

// `key = "value"` lines (release.toml / RELEASE.toml / or the plain VERSION.txt).
std::string Value(const std::string& text, const std::string& key) {
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    const size_t start = line.find_first_not_of(" \t");
    if (start == std::string::npos || line.compare(start, key.size(), key) != 0) {
      continue;
    }
    const size_t eq = line.find('=', start + key.size());
    if (eq == std::string::npos || line.find_first_not_of(" \t", start + key.size()) != eq) {
      continue;  // a longer key that starts the same
    }
    const size_t open = line.find('"', eq);
    const size_t close = open == std::string::npos ? open : line.find('"', open + 1);
    if (close != std::string::npos) {
      return line.substr(open + 1, close - open - 1);
    }
  }
  return {};
}

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), {});
}

// "0.1.0-alpha" -> {0,1,0} and "alpha".
void Split(const std::string& version, int numbers[3], std::string* pre) {
  numbers[0] = numbers[1] = numbers[2] = 0;
  const size_t dash = version.find('-');
  *pre = dash == std::string::npos ? "" : version.substr(dash + 1);
  std::sscanf(version.substr(0, dash).c_str(), "%d.%d.%d", &numbers[0], &numbers[1], &numbers[2]);
}

// Rank of a pre-release name: alpha < beta < rc < (none = the release).
int PreRank(const std::string& pre) {
  if (pre.empty()) return 100;
  if (pre.starts_with("rc")) return 3;
  if (pre.starts_with("beta")) return 2;
  if (pre.starts_with("alpha")) return 1;
  return 0;
}

// Two pre-release names of the same kind, by their numbers ("10" comes after
// "9"; as text, "1" would come before "9"): "alpha.10" after "alpha.9", then
// "alpha-exp-10" after "alpha-exp-9". Experimental builds lead up to their
// release, so the finished "alpha" comes after every "alpha-exp-<n>".
int CompareNumbered(const std::string& a, const std::string& b) {
  const auto number_after = [](const std::string& s, const char* mark, std::string* before, long none) {
    const size_t at = s.rfind(mark);
    *before = s.substr(0, at);
    return at == std::string::npos ? none : std::strtol(s.c_str() + at + std::strlen(mark), nullptr, 10);
  };
  std::string release_a, release_b, name_a, name_b;
  const long exp_a = number_after(a, "-exp-", &release_a, LONG_MAX);
  const long exp_b = number_after(b, "-exp-", &release_b, LONG_MAX);
  const long dot_a = number_after(release_a, ".", &name_a, 0);
  const long dot_b = number_after(release_b, ".", &name_b, 0);
  if (const int names = name_a.compare(name_b); names != 0) return names;
  if (dot_a != dot_b) return dot_a < dot_b ? -1 : 1;
  return exp_a < exp_b ? -1 : exp_a > exp_b ? 1 : 0;
}

// Same size and bytes?
bool SameContent(const fs::path& a, const fs::path& b) {
  std::error_code ec;
  if (fs::file_size(a, ec) != fs::file_size(b, ec) || ec) {
    return false;
  }
  return ReadFile(a) == ReadFile(b);
}

// Moves `from` to `to` if it exists (a folder of build state), replacing
// whatever `to` has.
bool MoveIfThere(const fs::path& from, const fs::path& to, std::string* message) {
  std::error_code ec;
  if (!fs::exists(from, ec)) {
    return true;
  }
  fs::remove_all(to, ec);
  fs::create_directories(to.parent_path(), ec);
  fs::rename(from, to, ec);
  if (ec) {
    *message += "couldn't move " + from.string() + ": " + ec.message() + "\n";
    return false;
  }
  return true;
}

}  // namespace

bool Newer(const std::string& a, const std::string& b) {
  int na[3], nb[3];
  std::string pa, pb;
  Split(a, na, &pa);
  Split(b, nb, &pb);
  for (int i = 0; i < 3; ++i) {
    if (na[i] != nb[i]) {
      return na[i] > nb[i];
    }
  }
  if (PreRank(pa) != PreRank(pb)) {
    return PreRank(pa) > PreRank(pb);
  }
  return CompareNumbered(pa, pb) > 0;  // "alpha.10" after "alpha.9" after "alpha"
}

bool IsExperimental(const std::string& version) {
  return version.find("-exp-") != std::string::npos;
}

std::string WhatsNew(const std::string& markdown, const std::string& version) {
  std::istringstream in(markdown);
  std::string line, out;
  bool inside = false;
  const std::string heading = "### What's new in " + version;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.starts_with("#")) {
      if (inside) break;              // the next section
      inside = line == heading;  // exactly: "exp-1" isn't "exp-10"
      continue;
    }
    if (!inside) continue;
    // Plain text: [label](url) -> label, then no ** / ` / * marks.
    std::string plain;
    for (size_t i = 0; i < line.size(); ++i) {
      if (line[i] == '[') {
        const size_t close = line.find("](", i);
        const size_t end = close == std::string::npos ? close : line.find(')', close);
        if (end != std::string::npos) {
          plain += line.substr(i + 1, close - i - 1);
          i = end;
          continue;
        }
      }
      if (line[i] == '`' || (line[i] == '*' && !(i == 0 && line.size() > 1 && line[1] == ' '))) {
        continue;
      }
      plain += line[i];
    }
    // A wrapped line of the same bullet / paragraph joins the one before
    // (the window wraps the text itself).
    const bool continues = !plain.empty() && plain[0] == ' ' && !out.empty() && out.back() == '\n' &&
                           out.size() >= 2 && out[out.size() - 2] != '\n';
    if (continues) {
      out.back() = ' ';
      plain.erase(0, plain.find_first_not_of(' '));
    }
    out += plain + "\n";
  }
  // Trim blank lines at both ends.
  const size_t first = out.find_first_not_of("\n");
  if (first == std::string::npos) return {};
  const size_t last = out.find_last_not_of("\n");
  return out.substr(first, last - first + 1);
}

std::string WhatsNewSince(const std::string& markdown, const std::string& installed) {
  std::istringstream in(markdown);
  const std::string heading = "### What's new in ";
  std::vector<std::string> versions;
  std::string line, out;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.starts_with(heading) && Newer(line.substr(heading.size()), installed)) {
      versions.push_back(line.substr(heading.size()));
    }
  }
  for (const std::string& version : versions) {
    if (!out.empty()) out += "\n\n";
    if (versions.size() > 1) out += version + "\n";
    out += WhatsNew(markdown, version);
  }
  return out;
}

std::string InstalledWhatsNew(const folders::Folders& folders) {
  if (folders.source.empty()) return {};
  return WhatsNew(ReadFile(folders.source / "tools" / "release" / "RELEASE_NOTES.md"),
                  InstalledVersion(folders));
}

std::string ReleasePage(const std::string& version) {
  if (IsExperimental(version)) return kReleasePages + version;  // (its tag has no "v")
  return std::string(kReleasePages) + "v" + version;
}

std::string InstalledVersion(const folders::Folders& folders) {
  if (folders.source.empty()) {
    return {};
  }
  std::string version = Value(ReadFile(folders.source / "RELEASE.toml"), "version");
  if (version.empty()) {
    version = ReadFile(folders.source / "VERSION.txt");
    version.erase(std::remove_if(version.begin(), version.end(), ::isspace), version.end());
  }
  return version;
}

Updater::Updater(folders::Folders folders, std::string feed)
    : folders_(std::move(folders)),
      feed_(std::move(feed)),
      installed_(InstalledVersion(folders_)) {
  if (feed_.empty()) feed_ = IsExperimental(installed_) ? kExperimentalFeed : kDefaultFeed;
}

Updater::~Updater() {
  if (thread_.joinable()) {
    thread_.join();
  }
}

// Fetches `url` into `file`, or prints it when `file` is empty: with curl
// (Windows has it), else, on a Linux desktop without it, with the build kit's
// own CMake (tools/download.cmake).
static std::vector<std::string> DownloadArgs(const std::string& url, const fs::path& file, int max_seconds) {
#if !defined(_WIN32)
  if (platform::FindProgram("curl").empty()) {
    const fs::path source = platform::SelfPath().parent_path() / "source";
    const fs::path cmake = source / "buildtools" / "cmake" / "bin" / "cmake";
    std::error_code ec;
    if (fs::is_regular_file(cmake, ec)) {
      std::vector<std::string> args = {cmake.string(), "-DURL=" + url};
      if (!file.empty()) args.push_back("-DFILE=" + file.string());
      args.insert(args.end(), {"-P", (source / "tools" / "download.cmake").string()});
      return args;
    }
  }
#endif
  if (file.empty()) return {"curl", "-fsSL", "--max-time", std::to_string(max_seconds), url};
  return {"curl", "-fL", "--retry", "2", "-o", file.string(), url};
}

void Updater::Check() {
  if (checking_.exchange(true)) {
    return;
  }
  if (thread_.joinable()) {
    thread_.join();
  }
  thread_ = std::thread([this] {
    bool ok = false;
    const std::string text = task_runner::Capture(
        DownloadArgs(feed_, {}, 20), &ok, {}, 25000);
    Release release;
    // One archive per system: "<system>_archive" / "<system>_sha256"
    // (tools/make_release.sh); plain "archive" / "sha256" = Linux, the
    // first format.
#if defined(_WIN32)
    const std::string system = "windows";
#else
    const std::string system = "linux";
#endif
    // An experimental feed names a version PER SYSTEM: a change to one
    // system's launcher only is an update there and nothing on the other.
    release.version = Value(text, system + "_version");
    if (release.version.empty()) release.version = Value(text, "version");
    release.archive = Value(text, system + "_archive");
    release.sha256 = Value(text, system + "_sha256");
#if !defined(_WIN32)
    if (release.archive.empty()) {
      release.archive = Value(text, "archive");
      release.sha256 = Value(text, "sha256");
    }
#endif
    release.date = Value(text, "date");
    if (const std::string updater = Value(text, "updater"); !updater.empty()) {
      release.updater = std::max(1, std::atoi(updater.c_str()));
    }
    // The new version's "What's new" (see update.h), only when it is newer.
    if (!release.version.empty() && Newer(release.version, installed_)) {
      std::string notes_url = Value(text, "notes_url");
      if (notes_url.empty()) {
        notes_url = std::string(kNotesAtTag) + "v" + release.version +
                    "/tools/release/RELEASE_NOTES.md";
      }
      bool notes_ok = false;
      const std::string markdown = task_runner::Capture(
          DownloadArgs(notes_url, {}, 15), &notes_ok, {}, 20000);
      if (notes_ok) {
        release.notes = IsExperimental(release.version) ? WhatsNewSince(markdown, installed_)
                                                        : WhatsNew(markdown, release.version);
      }
    }
    if (release.archive.find("://") != std::string::npos) {
      // Experimental builds: each has its own release, so its full address.
      release.archive_url = release.archive;
      release.archive = release.archive.substr(release.archive.rfind('/') + 1);
    } else {
      release.archive_url = feed_.substr(0, feed_.rfind('/') + 1) + release.archive;
    }
    std::lock_guard lock(mutex_);
    if (!ok || release.version.empty() || release.archive.empty()) {
      have_ = false;
      error_ = !ok ? "Couldn't reach the update server (offline?)."
            : release.version.empty() ? "The update information couldn't be read."
                                      : "No download for this system in the newest release yet.";
    } else {
      have_ = true;
      error_.clear();
      latest_ = release;
    }
    checking_ = false;
  });
}

bool Updater::Latest(Release* out, bool* available, std::string* error) {
  std::lock_guard lock(mutex_);
  *error = error_;
  if (!have_) {
    return false;
  }
  *out = latest_;
  *available = Newer(latest_.version, installed_);
  return true;
}

// Download, check and unpack `release` into <work>/new (Job and
// FreshInstallJob share these steps).
static void AddDownload(const Release& release, const fs::path& root, const fs::path& work,
                 std::vector<Command>* commands) {
  const fs::path archive = work / release.archive;
  Command prepare;
  prepare.title = trs("Preparing");
  prepare.function = [work](std::string* message) {
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / "new", ec);
    *message = ec ? "couldn't make " + work.string() + ": " + ec.message() : "";
    return !ec;
  };
  commands->push_back(std::move(prepare));

  commands->push_back({"Downloading " + release.version,
                       DownloadArgs(release.archive_url, archive, 0),
                       root});

  Command verify;
  verify.title = trs("Checking the download");
  verify.function = [archive, sha = release.sha256](std::string* message) {
    const std::string got = sha256::OfFile(archive);
    if (got.empty() || (!sha.empty() && got != sha)) {
      *message = "The download is damaged (SHA-256 " + got + ", expected " + sha + ").";
      return false;
    }
    *message = "SHA-256 matches.";
    return true;
  };
  commands->push_back(std::move(verify));

  // tar unpacks both formats: .tar.gz (Linux) and .zip (Windows' own tar.exe
  // is bsdtar, which reads zip files too).
  commands->push_back({"Unpacking", {"tar", "-xf", archive.string(), "-C", (work / "new").string()},
                       root});
}

// The unpacked release's top folder (whatever it's called), or "".
static fs::path UnpackedRelease(const fs::path& work) {
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(work / "new", ec)) {
    if (entry.is_directory(ec) && fs::exists(entry.path() / "source" / "RELEASE.toml", ec)) {
      return entry.path();
    }
  }
  return {};
}

std::vector<Command> FreshInstallJob(const Release& release, const fs::path& root) {
  const fs::path work = root / ".install";
  std::vector<Command> commands;
  AddDownload(release, root, work, &commands);
  Command place;
  place.title = trs("Putting the port's files in place");
  place.function = [root, work](std::string* message) {
    const fs::path fresh = UnpackedRelease(work);
    if (fresh.empty()) {
      *message = "The download isn't a release of this port (no source/RELEASE.toml).";
      return false;
    }
    std::error_code ec;
    fs::rename(fresh / "source", root / "source", ec);
    if (ec) {
      *message = "couldn't move source/ into " + root.string() + ": " + ec.message();
      return false;
    }
    fs::remove_all(work, ec);
    *message = "source/ in place.";
    return true;
  };
  commands.push_back(std::move(place));
  return commands;
}

// Gives every file of `incoming` the date the build needs: byte-identical to
// the one in `current` = that one's date, changed or new = now. The build
// compares dates, so it then redoes exactly what differs. Build output
// (out/, generated/, the SDK's download) isn't compared. Returns a line for
// the log.
static std::string RedateChanged(const fs::path& incoming, const fs::path& current) {
  std::error_code ec;
  const auto now = fs::file_time_type::clock::now();
  int changed = 0, same = 0;
  for (auto it = fs::recursive_directory_iterator(incoming, ec);
       !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    const fs::path relative = it->path().lexically_relative(incoming);
    if (relative == "out" || relative == "generated/default" || relative == "thirdparty/rexglue-sdk" ||
        relative == "game") {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(ec)) continue;
    const fs::path other = current / relative;
    std::error_code file_ec;
    if (fs::is_regular_file(other, file_ec) && SameContent(it->path(), other)) {
      fs::last_write_time(it->path(), fs::last_write_time(other, file_ec), file_ec);
      ++same;
    } else {
      fs::last_write_time(it->path(), now, file_ec);
      ++changed;
    }
  }
  return std::to_string(changed) + " files changed or new, " + std::to_string(same) + " unchanged.\n";
}

// THE SWAP (see the header, step 3), shared by the launcher's download and
// the installer's update (LocalUpdateJob): `new_src` (a complete new source/)
// takes the place of <root>/source, keeping the build state; the old one is
// moved to <work>/old-source. Appends to *message; false = nothing swapped.
static bool SwapSource(const fs::path& root, const fs::path& work, const fs::path& new_src, std::string* message) {
  {
    std::error_code ec;
    const fs::path old_src = root / "source";

    // Dates: unchanged files keep the old date, changed / new ones get now.
    *message = RedateChanged(new_src, old_src);

    // The build state moves into the new source tree. A new version WITH the
    // build kit (buildtools/kit.txt: the SDK ships ready-built, launcher/
    // setup.cpp "THE BUILD KIT") brings its own SDK: the old self-built one
    // (and its download) stays behind with the old source, never over the
    // new one. The game's build folder still moves (only what changed builds
    // again; its configure is fresh anyway).
    const bool new_has_kit = fs::exists(new_src / "buildtools" / "kit.txt", ec);
    // READY-BUILT (buildtools/prebuilt.txt): the new version builds nothing,
    // so no build state moves at all; the old source with its build (several
    // GB) is deleted once the swap is done.
    const bool new_prebuilt = fs::exists(new_src / "buildtools" / "prebuilt.txt", ec);
    std::vector<const char*> parts;
    if (!new_prebuilt) parts = {"out", "generated/default"};
    if (new_prebuilt) {
      *message += "the new version comes ready-built: the old build isn't kept.\n";
    } else if (!new_has_kit) {
      parts.push_back("thirdparty/rexglue-sdk");
      parts.push_back("thirdparty/rexglue-install");
    } else if (fs::exists(old_src / "thirdparty" / "rexglue-install", ec)) {
      *message += "the new version brings its own ready-built SDK: the old one isn't kept.\n";
    }
    bool ok = true;
    for (const char* part : parts) {
      ok = MoveIfThere(old_src / part, new_src / part, message) && ok;
    }
    if (!ok) {
      return false;  // nothing swapped yet; the old source still has the rest
    }
    // Old out, new in.
    const fs::path retired = work / "old-source";
    fs::remove_all(retired, ec);
    ec.clear();
    fs::rename(old_src, retired, ec);
    if (ec) {
      *message += "couldn't move the old source/ away: " + ec.message();
      return false;
    }
    fs::rename(new_src, old_src, ec);
    if (ec) {
      fs::rename(retired, old_src, ec);  // put the old one back
      *message += "couldn't put the new source/ in place";
      return false;
    }
    // (The old source in `retired` is the caller's: LocalUpdateJob keeps it
    // as the previous version, the others delete it with `work`.)
    return true;
  }
}

std::vector<Command> Updater::Job(const Release& release, const fs::path& launcher) {
  const fs::path root = folders_.root;
  const fs::path work = root / ".update";
  std::vector<Command> commands;
  AddDownload(release, root, work, &commands);

  Command swap;
  swap.title = trs("Swapping in the new version");
  swap.function = [root, work, launcher](std::string* message) {
    const fs::path fresh = UnpackedRelease(work);
    std::error_code ec;
    if (fresh.empty()) {
      *message = "The download isn't a release of this port (no source/RELEASE.toml).";
      return false;
    }
    if (!SwapSource(root, work, fresh / "source", message)) return false;
    // The launcher (replacing the running file is fine: rename) and the readme.
    for (const auto& entry : fs::directory_iterator(fresh, ec)) {
      if (!entry.is_regular_file(ec)) {
        continue;
      }
      const std::string name = entry.path().filename().string();
      const bool is_launcher = name != "READ ME FIRST.txt";
      const fs::path target =
          is_launcher && !launcher.empty() && launcher.parent_path() == root ? launcher
                                                                             : root / name;
      std::error_code move_ec;
#if defined(_WIN32)
      // Windows can't replace a running program's file, but it can RENAME
      // it: the running launcher moves aside to <name>.old (deleted at the
      // next start, main.cpp), then the new one takes its name.
      if (is_launcher && fs::exists(target, move_ec)) {
        fs::path aside = target;
        aside += ".old";
        fs::remove(aside, move_ec);
        fs::rename(target, aside, move_ec);
      }
#endif
      fs::rename(entry.path(), target, move_ec);
      if (move_ec) {
        *message += "couldn't replace " + target.string() + ": " + move_ec.message() + "\n";
      }
    }
    fs::remove_all(work, ec);
    *message += "Done: the new version is in place.";
    return true;
  };
  commands.push_back(std::move(swap));
  return commands;
}

std::vector<Command> LocalUpdateJob(const fs::path& new_source, const fs::path& root) {
  const fs::path work = root / ".update";
  std::vector<Command> commands;
  Command copy;
  copy.title = trs("Copying the new version's files");
  copy.function = [new_source, work](std::string* message) {
    std::error_code ec;
    fs::remove_all(work, ec);
    ec.clear();
    fs::create_directories(work, ec);
    fs::copy(new_source, work / "source", fs::copy_options::recursive, ec);
    *message = ec ? "couldn't copy " + new_source.string() + ": " + ec.message() : "";
    return !ec;
  };
  commands.push_back(std::move(copy));
  Command swap;
  swap.title = trs("Swapping in the new version");
  swap.function = [root, work](std::string* message) {
    if (!SwapSource(root, work, work / "source", message)) return false;
    std::error_code ec;
    // The old source/: kept as the previous version when the update keeps
    // one (StartBackup made <root>/previous), else removed with `work`.
    const fs::path previous = root / kPreviousFolder;
    if (fs::is_regular_file(previous / "version.txt", ec)) {
      fs::remove_all(previous / "source", ec);
      ec.clear();
      fs::rename(work / "old-source", previous / "source", ec);
      if (ec) *message += "(the old version's files couldn't be kept: " + ec.message() + ")\n";
    }
    fs::remove_all(work, ec);
    *message += "The new version's files are in place.";
    return true;
  };
  commands.push_back(std::move(swap));
  return commands;
}

// --- the self-update and the previous version (update.h) ---------------------

std::vector<Command> SelfUpdateJob(const Release& release, const fs::path& root,
                                   std::shared_ptr<fs::path> new_installer) {
  const fs::path work = root / kDownloadFolder;
  std::vector<Command> commands;
  AddDownload(release, root, work, &commands);
  Command find;
  find.title = trs("Starting the new version's installer");
  find.function = [work, new_installer](std::string* message) {
    const fs::path fresh = UnpackedRelease(work);
    std::error_code ec;
    const fs::path exe = fresh / install::kInstallerName;
    if (fresh.empty() || !fs::is_regular_file(exe, ec)) {
      *message = "The download has no Mind over Recomp.exe (not a release of this port?).";
      return false;
    }
    *new_installer = exe;
    *message = exe.string();
    // The .zip itself isn't needed any more (64 MB): only what's unpacked.
    for (const auto& entry : fs::directory_iterator(work, ec)) {
      if (entry.is_regular_file(ec)) fs::remove(entry.path(), ec);
    }
    return true;
  };
  commands.push_back(std::move(find));
  return commands;
}

std::string ProgramVersion(const fs::path& root) {
  std::string version = ReadFile(root / "program" / "version.txt");
  while (!version.empty() && std::isspace(static_cast<unsigned char>(version.back()))) version.pop_back();
  return version;
}

bool UnfinishedUpdate(const folders::Folders& folders) {
  std::error_code ec;
  if (folders.root.empty() || folders.source.empty() ||
      !fs::is_regular_file(folders.source / "buildtools" / "prebuilt.txt", ec)) {
    return false;
  }
  return ProgramVersion(folders.root) != InstalledVersion(folders);
}

bool StartBackup(const fs::path& root, const std::string& version, std::string* message) {
  const fs::path previous = root / kPreviousFolder;
  std::error_code ec;
  fs::remove_all(previous, ec);
  ec.clear();
  fs::create_directories(previous, ec);
  // (Its own error code: "no such file" there isn't a failed backup.)
  std::error_code exe_ec;
  if (!ec && fs::is_regular_file(root / install::kInstallerName, exe_ec)) {
    fs::copy_file(root / install::kInstallerName, previous / install::kInstallerName,
                  fs::copy_options::overwrite_existing, ec);
  }
  if (ec) {
    *message = "couldn't keep the current version in " + previous.string() + ": " + ec.message();
    fs::remove_all(previous, ec);
    return false;
  }
  // version.txt LAST: its presence says "a previous version is being kept".
  std::ofstream(previous / "version.txt") << version << "\n";
  *message = "version " + version + " kept in " + previous.string();
  return true;
}

void KeepSteamFile(const fs::path& program, const fs::path& fresh, std::string* message) {
  for (const char* name : {"steam_api64.dll", "libsteam_api.so"}) {
    std::error_code ec;  // (its own: a missing file is the normal case)
    if (!fs::is_regular_file(program / name, ec) || fs::exists(fresh / name, ec)) continue;
    fs::copy_file(program / name, fresh / name, ec);
    *message += ec ? "couldn't keep " + std::string(name) + ": " + ec.message() + "\n"
                   : std::string(name) + " (Steam) kept.\n";
  }
}

Command KeepProgramCommand(const fs::path& root) {
  Command keep;
  keep.title = trs("Keeping the current game, in case the new one doesn't build");
  keep.function = [root](std::string* message) {
    const fs::path from = root / "program", to = root / kPreviousFolder / "program";
    std::error_code ec;
    if (!fs::is_directory(from, ec)) return true;  // no game yet: nothing to go back to
    fs::copy(from, to, fs::copy_options::recursive, ec);
    *message = ec ? "couldn't copy " + from.string() + ": " + ec.message() : "program copied.";
    return !ec;
  };
  return keep;
}

// <root>/user/skipped-update.txt: the one version not to install by itself.
static fs::path SkipFile(const fs::path& root) { return root / "user" / "skipped-update.txt"; }

void SkipVersion(const fs::path& root, const std::string& version) {
  std::ofstream(SkipFile(root)) << version << "\n";
}

bool IsSkipped(const fs::path& root, const std::string& version) {
  std::string skipped;
  std::ifstream(SkipFile(root)) >> skipped;
  return !skipped.empty() && skipped == version;
}

std::string PreviousVersion(const fs::path& root) {
  const fs::path previous = root / kPreviousFolder;
  std::error_code ec;
  if (!fs::is_directory(previous / "program", ec)) return {};
  std::string version = ReadFile(previous / "version.txt");
  while (!version.empty() && std::isspace(static_cast<unsigned char>(version.back()))) version.pop_back();
  return version;
}

bool Rollback(const fs::path& root, std::string* message) {
  const fs::path previous = root / kPreviousFolder;
  const std::string version = PreviousVersion(root);
  if (version.empty()) {
    *message = "no previous version is kept";
    return false;
  }
  std::error_code ec;
  // Each part: the current one aside (<part>.bad), the kept one in; on a
  // failure the current one goes back. source/ is optional (an update that
  // failed before swapping it left the current one, which is still the old).
  std::vector<std::string> swapped;
  auto swap_in = [&](const char* part) {
    const fs::path kept = previous / part, live = root / part, bad = root / (std::string(part) + ".bad");
    if (!fs::exists(kept, ec)) return true;
    fs::remove_all(bad, ec);
    ec.clear();
    if (fs::exists(live, ec)) fs::rename(live, bad, ec);
    if (ec) {
      *message += "couldn't move " + live.string() + " aside: " + ec.message() + "\n";
      return false;
    }
    fs::rename(kept, live, ec);
    if (ec) {
      *message += "couldn't put " + kept.string() + " back: " + ec.message() + "\n";
      std::error_code back;
      fs::rename(bad, live, back);
      return false;
    }
    swapped.push_back(part);
    return true;
  };
  if (!swap_in("program") || !swap_in("source")) {
    // Undo the parts already swapped: the install stays as it was.
    for (const std::string& part : swapped) {
      std::error_code undo;
      fs::rename(root / part, previous / part, undo);
      fs::rename(root / (part + ".bad"), root / part, undo);
    }
    return false;
  }
  // A build made on this PC (experimental builds): the build state goes back
  // under the old source too, or the next update would compile everything.
  // It was made from the NEWER source: the files that differ between the two
  // get a new date first, so the next build redoes exactly those.
  const fs::path bad_source = root / "source.bad";
  if (fs::is_directory(bad_source / "out", ec) && !fs::exists(root / "source" / "out", ec)) {
    RedateChanged(root / "source", bad_source);
    for (const char* part : {"out", "generated/default"}) {
      MoveIfThere(bad_source / part, root / "source" / part, message);
    }
  }
  // The installer: Windows can't overwrite a running exe but can rename it
  // (this may be the running one): the current one goes to <name>.old
  // (deleted at the next start), the kept one is copied in.
  const fs::path exe = root / install::kInstallerName;
  if (fs::is_regular_file(previous / install::kInstallerName, ec)) {
    fs::path aside = exe;
    aside += ".old";
    fs::remove(aside, ec);
    ec.clear();
    if (fs::exists(exe, ec)) fs::rename(exe, aside, ec);
    ec.clear();
    fs::copy_file(previous / install::kInstallerName, exe, fs::copy_options::overwrite_existing, ec);
    if (ec) *message += "couldn't put the old Mind over Recomp.exe back: " + ec.message() + "\n";
  }
  for (const std::string& part : swapped) fs::remove_all(root / (part + ".bad"), ec);
  fs::remove_all(previous, ec);
  *message += "version " + version + " is back in place.";
  return true;
}

}  // namespace update
