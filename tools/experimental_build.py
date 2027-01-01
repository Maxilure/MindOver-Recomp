#!/usr/bin/env python3
"""experimental_build.py -- what an experimental build is, and for whom

.github/workflows/experimental.yml runs on every push to the `experimental`
branch. This answers its questions (plain git, no other tools):

  plan   which systems get an update, and its version
         A change to one system's launcher is an update for that system only.
         Notes, docs and pictures are an update for nobody.
  notes  the release page: "What's new" = tools/release/notes/v<version>.md
         if somebody wrote one for this build, then the commits since the
         build before it; and history.md, the same of all builds, for the
         launcher
  feed   the update feed (launcher/update.h): the systems that weren't built
         this time keep their last version

VERSIONS: <the next release>-exp-<n>: 0.3.0-alpha-exp-1, 0.3.0-alpha-exp-2, ...
n counts the builds PUBLISHED for that release, so a failed or cancelled run
uses up no number. Once the release is out as stable, NEXT (below) becomes the
one after it and the count starts again: 0.3.1-alpha-exp-1.
GAME BUILD: the n of the last build that changed the game itself. Online
co-op compares that one (src/build_version.h), so an update of only the
Windows installer doesn't part Windows and Linux players.

  python3 tools/experimental_build.py plan --feed old-release.toml --published names.txt [--force]
  python3 tools/experimental_build.py notes --version V --since COMMIT --history old.md --out DIR
  python3 tools/experimental_build.py feed --feed old.toml --parts DIR --game-build N --out release.toml
"""
import argparse
import datetime
import fnmatch
import pathlib
import re
import subprocess

# The release these builds lead to. Raise it only when that one is officially
# out as stable (0.3.0-alpha -> 0.3.1-alpha): the build number restarts at 1.
NEXT = "0.3.0-alpha"
REPO = "https://github.com/Maxilure/MindOver-Recomp"

# Which changes reach whom. A path in none of these lists = the game itself,
# both systems (so a forgotten path costs an update too many, never one too few).
WINDOWS = ["launcher/installer.*", "launcher/install.*", "launcher/platform_win.cpp", "launcher/icon/*",
           "tools/release/READ_ME_FIRST_windows.txt",
           ".github/workflows/windows-parts.yml"]
# (The Linux launcher's own window: Windows ships only the installer.)
LINUX = ["launcher/main.cpp", "launcher/folder_page.*", "launcher/platform_posix.cpp", "launcher/desktop_entry.*", "launcher/game_process.*",
         "launcher/report.*", "launcher/saves.*", "launcher/settings.*", "launcher/settings_page.*",
         "tools/release/READ_ME_FIRST.txt", "tools/linux_kit.sh", "tools/make_appimage.sh", "tools/release/AppRun",
         "tools/download.cmake",
         "tools/release/appimage-*", ".github/workflows/linux-parts.yml"]
NOBODY = ["docs/*", "*.md", ".github/ISSUE_TEMPLATE/*", ".gitignore",
          "tools/ghidra/*", ".github/workflows/release.yml"]
# Both launchers, but not the game: an update for both that keeps the game build.
LAUNCHERS = ["launcher/*", "tools/mod_kit/*", "tools/subtitle_editor/*", "tools/build_mod_kit.sh",
             "tools/make_release.sh", "tools/release/*", "tools/experimental_build.py", ".github/*"]


def git(*args: str) -> str:
    return subprocess.run(["git", *args], check=True, capture_output=True, text=True).stdout.strip()


def matches(path: str, patterns: list) -> bool:
    return any(fnmatch.fnmatch(path, p) for p in patterns)


def reach(paths: list) -> set:
    """Which of "windows", "linux", "game" these changed files touch."""
    out = set()
    for path in paths:
        if matches(path, WINDOWS):
            out.add("windows")
        elif matches(path, LINUX):
            out.add("linux")
        elif not matches(path, NOBODY):
            out |= {"windows", "linux"}
            if not matches(path, LAUNCHERS):
                out.add("game")
    return out


def changed(old: str, new: str = "HEAD") -> list:
    return git("diff", "--name-only", "--no-renames", old, new).splitlines()


def values(path) -> dict:
    """key = "value" lines of a feed ({} = no feed yet)."""
    if not path or not pathlib.Path(path).is_file():
        return {}
    return dict(re.findall(r'^(\w+) = "([^"\n]*)"$', pathlib.Path(path).read_text(), re.M))


def last_number(texts: list) -> int:
    """The highest build number of NEXT in these texts (0 = none yet)."""
    found = re.findall(re.escape(NEXT) + r"-exp-(\d+)", "\n".join(texts))
    return max(map(int, found), default=0)


def plan(args) -> None:
    feed = values(args.feed)
    # The feed AND the published releases' names: a run stopped halfway
    # through publishing can leave a release the feed doesn't name yet.
    names = pathlib.Path(args.published).read_text() if args.published else ""
    last = last_number([*feed.values(), names])
    number = last + 1
    reached = set()  # what changed since each system's last build
    since = ""       # the last build's commit (of the two systems', the newer)
    out = {"version": f"{NEXT}-exp-{number}"}
    for system in ("windows", "linux"):
        commit = feed.get(system + "_commit", "")
        # Everybody gets the first build of a new release. No build yet, or
        # its commit is gone (a rewritten branch): build it too.
        known = commit and subprocess.run(["git", "merge-base", "--is-ancestor", commit, "HEAD"],
                                                   capture_output=True).returncode == 0
        if known and (not since or git("merge-base", since, commit) == since):
            since = commit
        touched = reach(changed(commit)) if known else set()
        if not known or not last:
            touched = {"windows", "linux", "game"}
        # The game's own changes are in the newest build of EITHER system (a
        # game change always goes to both), so both must miss them to count.
        reached = touched if system == "windows" else reached & touched
        out[system] = str(bool(args.force or system in touched)).lower()
    out["any"] = str("true" in (out["windows"], out["linux"])).lower()
    out["game_build"] = number if "game" in reached else feed.get("game_build", number)
    out["since"] = since
    print("\n".join(f"{key}={value}" for key, value in out.items()))


def written_notes(version: str) -> str:
    """The hand-written notes of this build ("" = there are none)."""
    path = pathlib.Path(__file__).resolve().parent / "release" / "notes" / f"v{version}.md"
    if not path.is_file():
        return ""
    text = re.sub(r"<!--.*?-->", "", path.read_text(encoding="utf-8"), flags=re.S).strip()
    # The launcher's section ends at the next heading (update.cpp WhatsNew).
    if re.search(r"^#", text, re.M):
        raise SystemExit(f"{path.name}: a line starts with '#': use a **bold label**, the launcher stops at headings")
    return text


def notes(args) -> None:
    # The commits since the last build (the very first: the latest 25).
    span = [f"{args.since}..HEAD"] if args.since else ["-n", "25", "HEAD"]
    lines = git("log", "--no-merges", "--format=%s\t%h\t%H", *span).splitlines()
    # (The heading's form is what launcher/update.cpp WhatsNew looks for.)
    new = f"### What's new in {args.version}\n\n"
    written = written_notes(args.version)
    if written:
        new += written + "\n\n**All changes in the code**\n\n"
    for line in lines:
        subject, short, full = line.rsplit("\t", 2)
        new += f"- {subject} ([{short}]({REPO}/commit/{full}))\n"
    if not lines:
        new += "- Nothing in the port itself: the same code, built again\n"
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    # The launcher's file: this build's list on top of the older ones (50 at most).
    old = pathlib.Path(args.history).read_text(encoding="utf-8") if args.history else ""
    older = ["### What's new in " + part.strip() + "\n" for part in old.split("### What's new in ")[1:]]
    (out / "history.md").write_text("\n".join([new, *older[:49]]), encoding="utf-8")

    page = new
    if args.since:
        page += f"\n[Every changed line]({REPO}/compare/{args.since}...{git('rev-parse', 'HEAD')})\n"
    page += ("\n### Which file\n\n"
             "- **Windows:** the `.zip`. Unpack it and open **Mind over Recomp.exe**.\n"
             "- **Linux:** the `.AppImage`. Allow it to run (Properties) and open it: it brings its own build tools. "
             "(The `.tar.gz` holds the same files.)\n"
             "- Not there? This build changed nothing for that system: take its newest one from the "
             f"[experimental page]({REPO}/releases/tag/experimental).\n")
    page += (f"\n### What this is\n\n"
             f"An **experimental build**: the newest changes, made automatically and hardly tested. It installs next "
             f"to a normal version, in its own folder with its own saves, and updates itself. For something "
             f"steadier, get the [latest release]({REPO}/releases/latest).\n\n"
             f"You need your own disc image (USA version, Xbox 360). The game is built on your PC: the first time "
             f"takes a while, updates only build what changed. Found a bug? "
             f"[Report it]({REPO}/issues/new/choose) with the version shown in the corner of the game.\n")
    (out / "page.md").write_text(page, encoding="utf-8")


def feed(args) -> None:
    old, new = values(args.feed), {}
    for part in sorted(pathlib.Path(args.parts).rglob("feed-*.toml")):
        new.update(values(part))
    # Each build is its own release: a system that got nothing this time keeps
    # pointing at the older release that has its download.
    for system in ("windows", "linux"):
        if system + "_archive" in new:
            new[system + "_archive"] = f"{REPO}/releases/download/{new[system + '_version']}/{new[system + '_archive']}"
    lines = ["# The update feed of Mind over Recomp's EXPERIMENTAL builds (launcher/update.h).",
             'updater = "1"',
             f'game_build = "{args.game_build}"',
             f'date = "{datetime.datetime.now(datetime.timezone.utc):%Y-%m-%d}"',
             f'notes_url = "{REPO}/releases/download/experimental/history.md"']
    for system in ("windows", "linux"):
        source = new if system + "_archive" in new else old
        for key in ("version", "commit", "archive", "sha256"):
            if f"{system}_{key}" in source:
                lines.append(f'{system}_{key} = "{source[f"{system}_{key}"]}"')
    pathlib.Path(args.out).write_text("\n".join(lines) + "\n", encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(required=True)
    p = commands.add_parser("plan")
    p.add_argument("--feed")
    p.add_argument("--published", help="a file with the published releases' tags")
    p.add_argument("--force", action="store_true")
    p.set_defaults(run=plan)
    p = commands.add_parser("notes")
    p.add_argument("--version", required=True)
    p.add_argument("--since", default="")
    p.add_argument("--history")
    p.add_argument("--out", required=True)
    p.set_defaults(run=notes)
    p = commands.add_parser("feed")
    p.add_argument("--feed")
    p.add_argument("--parts", required=True)
    p.add_argument("--game-build", required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(run=feed)
    args = parser.parse_args()
    args.run(args)


if __name__ == "__main__":
    main()
