// =============================================================================
// app_restart.cpp -- close the game and start it again (see app_restart.h)
// =============================================================================
#include "app_restart.h"
#include "net/state_sync.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")  // CommandLineToArgvW
#else
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <iterator>
#if defined(__linux__)
#include <linux/close_range.h>
#include <sys/syscall.h>
#endif
#endif

#include <rex/logging.h>

namespace app_restart {
namespace {

// An argument of the first start the new one must NOT get, and whether the
// NEXT argument is its value ("--load_save 3", "--online_join 1.2.3.4"):
//   --load_save   the quick load of the first start;
//   --online_host / --online_join (2026-12-20): the restart LEAVES the online
//     session (net::Shutdown below). Kept, they made the new run host again
//     on the same port (the guests' links carried on as if nothing happened)
//     or join again, and it opened the lobby; a restart lands in the main
//     menu, never in a lobby.
bool Dropped(const std::string& arg, const std::string* next, bool* takes_next) {
  *takes_next = false;
  for (const char* name : {"--load_save", "--online_host", "--online_join"}) {
    const std::string n = name;
    if (arg.rfind(n + "=", 0) == 0) return true;
    if (arg != n) continue;
    // "--online_host" alone is a switch; its value may follow it.
    if (n == "--online_host") {
      *takes_next = next && (*next == "true" || *next == "false" || *next == "1" || *next == "0");
    } else {
      *takes_next = next != nullptr;
    }
    return true;
  }
  return false;
}

void FlushLog() {
  if (auto logger = rex::GetLogger()) logger->flush();
}

}  // namespace

#if defined(_WIN32)

void RestartNow() {
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) {
    REXLOG_WARN("Restart: couldn't read the command line");
    return;
  }
  // Rebuild it, quoting every argument (Windows' own rules: backslashes
  // before a quote doubled, quotes escaped).
  std::wstring line;
  for (int i = 0; i < argc; ++i) {
    std::wstring a = argv[i];
    const std::string narrow(a.begin(), a.end());
    const std::wstring wnext = i + 1 < argc ? std::wstring(argv[i + 1]) : std::wstring();
    const std::string next(wnext.begin(), wnext.end());
    bool takes_next = false;
    if (i > 0 && Dropped(narrow, i + 1 < argc ? &next : nullptr, &takes_next)) {
      if (takes_next) ++i;  // its value too
      continue;
    }
    if (!line.empty()) line += L' ';
    line += L'"';
    size_t slashes = 0;
    for (wchar_t c : a) {
      if (c == L'\\') {
        ++slashes;
      } else {
        if (c == L'"') line.append(slashes + 1, L'\\');
        slashes = 0;
      }
      line += c;
    }
    line.append(slashes, L'\\');
    line += L'"';
  }
  LocalFree(argv);
  wchar_t exe[MAX_PATH * 4] = {};
  GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  REXLOG_INFO("Restart: starting the game again");
  FlushLog();
  if (!CreateProcessW(exe, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    REXLOG_WARN("Restart: couldn't start the game again (error {})", GetLastError());
    return;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  net::Shutdown();  // online: say goodbye first (crash_mom_app.h OnWindowCloseRequested)
  std::_Exit(0);  // as closing the window does (ReXApp::OnClosing)
}

#else

void RestartNow() {
  // The command line as started: NUL-separated in /proc/self/cmdline.
  std::ifstream in("/proc/self/cmdline", std::ios::binary);
  const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::vector<std::string> args;
  for (size_t start = 0; start < raw.size();) {
    const size_t end = raw.find('\0', start);
    args.push_back(raw.substr(start, end - start));
    if (end == std::string::npos) break;
    start = end + 1;
  }
  if (args.empty()) {
    REXLOG_WARN("Restart: couldn't read the command line");
    return;
  }
  std::vector<std::string> kept{args[0]};
  for (size_t i = 1; i < args.size(); ++i) {
    bool takes_next = false;
    if (Dropped(args[i], i + 1 < args.size() ? &args[i + 1] : nullptr, &takes_next)) {
      if (takes_next) ++i;  // its value too
      continue;
    }
    kept.push_back(args[i]);
  }
  std::vector<char*> argv;
  for (std::string& a : kept) argv.push_back(a.data());
  argv.push_back(nullptr);
  REXLOG_INFO("Restart: starting the game again ({} arguments)", kept.size() - 1);
  // ONLINE (2026-12-20): say goodbye first, as closing the window does
  // (crash_mom_app.h OnWindowCloseRequested; the Windows path above does it
  // too). A host's goodbye ends the session on every guest at once (their
  // "the host left" box), a guest's frees its place on the host. Without it
  // the socket just closed and nobody heard a thing.
  net::Shutdown();
  FlushLog();
  // Everything but stdin / stdout / stderr closes in the new program: the
  // debug console's socket, the log file (opened again by the new run), the
  // GPU's files.
#if defined(__linux__) && defined(SYS_close_range)
  syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC);
#else
  for (int fd = 3; fd < 1024; ++fd) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
  execv("/proc/self/exe", argv.data());
  REXLOG_WARN("Restart: couldn't start the game again (execv failed)");
}

#endif

}  // namespace app_restart
