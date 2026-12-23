#!/usr/bin/env python3
"""compile_check.py -- stand-in headers, to compile the port WITHOUT the game

The port's source needs headers that `rexglue codegen` makes from the player's
default.xex. GitHub's machines have no disc, so until now nothing there could
notice that a commit doesn't compile on Windows: the first to find out would
have been every tester whose launcher builds the update.

This writes headers with the same names that are enough to COMPILE our own
files (never to link or run a game), and hold nothing of the game:

  crash_mom_pch.h    the SDK's own template (resources/templates/codegen/
                     pch_h.inja) with made-up sizes
  crash_mom_funcs.h  one declaration for each function name our source
                     already mentions (sub_XXXXXXXX), nothing else
  crash_mom_init.h   both of them

It also refuses what the compiler can't see file by file: the same game
function replaced in two places (two REX_FUNC(sub_X)), a link error later.

Use (what .github/workflows/experimental.yml does):
  python3 tools/compile_check.py <folder>
  cmake --preset ... -DCRASHMOM_COMPILE_CHECK=<folder>
  cmake --build ... --target crash_mom_compile_check
Not covered: linking, the analysis fixes in crash_mom_manifest.toml, playing.
"""
import collections
import pathlib
import re
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
TEMPLATES = REPO / "thirdparty/rexglue-sdk/resources/templates"


def render(text: str) -> str:
    """The template with every switch off and made-up numbers.

    Only the three things the SDK's template uses: {% include %},
    {% if %}..[{% else %}..]{% endif %} (no nesting) and {{ value }}.
    """
    text = re.sub(r'\{% include "([^"]+)" %\}',
                  lambda m: render((TEMPLATES / m.group(1)).read_text()), text)
    text = re.sub(r"\{% if [^%]*%\}(.*?)\{% endif %\}",
                  lambda m: m.group(1).split("{% else %}")[1] if "{% else %}" in m.group(1) else "",
                  text, flags=re.S)
    text = re.sub(r"\{\{ *image_base *\}\}", "0x82000000", text)
    text = re.sub(r"\{\{ *code_base *\}\}", "0x82010000", text)
    text = re.sub(r"\{\{[^}]*\}\}", "0x10000", text)
    left = re.search(r"\{[%{][^\n]*", text)
    if left:
        sys.exit(f"compile_check: the SDK's template has something new: {left.group(0)}")
    return text


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)

    names = set()
    replaced = collections.defaultdict(list)
    for path in sorted((REPO / "src").rglob("*")):
        if path.suffix not in (".cpp", ".h", ".inc"):
            continue
        text = path.read_text(encoding="utf-8")
        names.update(re.findall(r"\bsub_[0-9A-F]{8}\b", text))
        names.update(m[len("__imp__"):] for m in re.findall(r"\b__imp__sub_[0-9A-F]{8}\b", text))
        # A definition: REX_FUNC(sub_X) { at the start of a line (or after extern "C").
        for name in re.findall(r'^(?:extern "C" )?REX_FUNC\((sub_[0-9A-F]{8})\)\s*\{', text, re.M):
            replaced[name].append(str(path.relative_to(REPO)))

    twice = {n: files for n, files in replaced.items() if len(files) > 1}
    if twice:
        for name, files in sorted(twice.items()):
            print(f"compile_check: {name} is replaced in more than one place: {', '.join(files)}")
        sys.exit(1)

    pch = render((TEMPLATES / "codegen/pch_h.inja").read_text())
    (out / "crash_mom_pch.h").write_text(pch)
    (out / "crash_mom_funcs.h").write_text(
        "// Stand-in made by tools/compile_check.py: only names our own source mentions.\n"
        '#pragma once\n#include "crash_mom_pch.h"\n'
        + "".join(f"DECLARE_REX_FUNC({n});\n" for n in sorted(names)))
    (out / "crash_mom_init.h").write_text(
        '#pragma once\n#include "crash_mom_pch.h"\n#include "crash_mom_funcs.h"\n')
    # src/main.cpp (written by the SDK's `rexglue init`) names the header by its
    # place in the repo: the same place, inside the stand-in folder.
    (out / "generated/default").mkdir(parents=True, exist_ok=True)
    (out / "generated/default/crash_mom_init.h").write_text(
        '#pragma once\n#include "../../crash_mom_init.h"\n')
    print(f"compile_check: {len(names)} function names, {len(replaced)} replaced, headers in {out}")


if __name__ == "__main__":
    main()
