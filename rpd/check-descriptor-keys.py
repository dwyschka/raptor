#!/usr/bin/env python3
"""
check-descriptor-keys.py -- die Deskriptor-Schlüssel an drei Stellen vergleichen.

    python3 rpd/check-descriptor-keys.py

Es gibt sie dreifach, und nichts im Compiler verbindet die drei:

  1. rpd_layout_override() in rpd_mbuffer.c -- wer einen Schlüssel umsetzen kann
  2. keys[] in load_layout()  in rpd_main.c -- wen die Config überhaupt fragt
  3. die Tabelle in CONFIG.md              -- was Leute abschreiben

Driften sie auseinander, ist das Ergebnis still: ein Schlüssel in (1) aber nicht
in (2) ist toter Code (genau so waren wall_sec_off, capture_us_off, codec_off,
samples_off und khz_off monatelang nicht erreichbar). Einer in (3) aber nicht in
(2) ist eine Doku, die zu einer Config führt, die nichts tut.

Exit 0 wenn alle drei übereinstimmen, sonst 1 mit Differenz.
"""
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent


def between(text, start, end):
    i = text.index(start)
    return text[i : text.index(end, i)]


def main():
    main_c = (HERE / "rpd_main.c").read_text()
    mbuf_c = (HERE / "rpd_mbuffer.c").read_text()
    doc = (HERE / "CONFIG.md").read_text()

    asked = set(
        re.findall(r'"([a-z_]+)"', between(main_c, "static const char *keys[] = {", "};"))
    )
    known = set(
        re.findall(r'\{"([a-z_]+)",', between(mbuf_c, "int rpd_layout_override", "\t};"))
    )
    documented = set(
        re.findall(
            r"\| `([a-z_]+)` \|",
            between(doc, "### Frame-Deskriptor", "#### Was beim Start"),
        )
    )

    rc = 0
    for label, a, b in (
        ("rpd_layout_override() kennt sie, load_layout() fragt sie nie (toter Code)",
         known, asked),
        ("load_layout() fragt sie, rpd_layout_override() kennt sie nicht",
         asked, known),
        ("dokumentiert, aber von load_layout() nicht gefragt (Doku lügt)",
         documented, asked),
        ("von load_layout() gefragt, aber nicht dokumentiert",
         asked, documented),
    ):
        diff = sorted(a - b)
        if diff:
            print(f"FEHLER: {label}: {', '.join(diff)}", file=sys.stderr)
            rc = 1

    if rc == 0:
        print(f"ok -- {len(asked)} Deskriptor-Schlüssel, in Code und Doku identisch")
    return rc


if __name__ == "__main__":
    sys.exit(main())
