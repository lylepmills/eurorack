#!/usr/bin/env python3
"""A package written against EngineParameters::macro still compiles.

The fourth control's field was renamed `twist` on 2026-12-11. Packages keep
compiling because every package compile defines `macro` as `twist` (a lexical
alias with no code cost). That is only safe while nothing compiled beside a
package uses `macro` as an identifier, so the first test guards that, and the
second runs `check` on a fresh package edited back to the old spelling.
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SDK_DIR = Path(__file__).resolve().parents[1]
REPO = SDK_DIR.parents[1]
SOURCE_SUFFIXES = {".h", ".hpp", ".cc", ".cpp", ".c"}
# Everything a package's translation units can include.
SHARED_TREES = ("plaits", "braids", "stmlib", "alt_firmwares/plaits_lab_sdk/vcv/src")
TOKEN = re.compile(r"\bmacro\b")


def code_only(text: str) -> str:
    """The text with comments, string and character literals blanked out."""
    pattern = re.compile(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'',
        re.S)
    return pattern.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)


class TwistAliasTest(unittest.TestCase):
    def test_no_shared_source_uses_macro_as_an_identifier(self) -> None:
        offenders = []
        for tree in SHARED_TREES:
            for path in sorted((REPO / tree).rglob("*")):
                if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                    continue
                code = code_only(path.read_text(encoding="utf-8", errors="replace"))
                for number, line in enumerate(code.splitlines(), 1):
                    if TOKEN.search(line):
                        offenders.append(f"{path.relative_to(REPO)}:{number}")
        self.assertEqual(
            offenders, [],
            "-Dmacro=twist would rewrite these identifiers in every package build")

    def test_a_package_reading_macro_still_checks(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            package = Path(directory) / "legacy"
            subprocess.run(
                [sys.executable, "-B", str(SDK_DIR / "plaits_lab.py"), "init", str(package),
                 "--author", "Test Bench", "--name", "Legacy Macro Probe"],
                capture_output=True, text=True, check=True)
            sources = [p for p in package.rglob("*.cc") if "parameters.twist" in p.read_text()]
            self.assertTrue(sources, "the template no longer reads parameters.twist")
            for source in sources:
                text = source.read_text().replace(
                    "parameters.twist",
                    "ApplyMacro(0.5f, 0.0f, 1.0f, parameters.macro)")
                source.write_text(text)
            result = subprocess.run(
                [sys.executable, "-B", str(SDK_DIR / "plaits_lab.py"), "check", str(package)],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
