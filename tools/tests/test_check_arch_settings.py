import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check_arch_settings

DOC = """# ArchGPU code in ArchPC

## Settings of the arch build

| Variable | Values |
|---|---|
| `ARCH_ALPHA` | `0` or `1` |
| `ARCH_BETA`, `ARCH_GAMMA` | number |
| `ARCH_DELTA` | path |

Prose that names `ARCH_PROSE` is not a row.

## Updating

| `ARCH_AFTER` | a row of another section |
"""

CODE = """#include <cstdlib>
static bool a = std::getenv("ARCH_ALPHA") != nullptr;
static bool b = Switch("ARCH_BETA");
static const Flag Flags[] = {{"ARCH_GAMMA", &Options::gamma}};
static int d = load("ARCH_DELTA", value);
static const char* e = u8"ARCH_DELTA";
static const char* f = "ARCH_ALPHA must be 0 or 1";
// std::getenv("ARCH_COMMENTED")
static const char* g = "not ARCH_INSIDE";
static const char* h = std::getenv("PATH");
static const char* i = R"(ARCH_RAW)";
"""


class CheckArchSettingsTests(unittest.TestCase):
    def tree(self, files, doc=DOC):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        for name, text in files.items():
            path = root / "core" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        (root / "doc.md").write_text(doc, encoding="utf-8")
        return root

    def run_check(self, root):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = check_arch_settings.main(["--root", str(root / "core"), "--doc", str(root / "doc.md")])
        return status, out.getvalue()

    def test_reads_by_any_function_are_found(self):
        found, prefixes = check_arch_settings.reads(self.tree({"a.cpp": CODE}) / "core")
        self.assertEqual(sorted(found), ["ARCH_ALPHA", "ARCH_BETA", "ARCH_DELTA", "ARCH_GAMMA"])
        self.assertEqual(prefixes, {})

    def test_documented_tree_passes(self):
        status, text = self.run_check(self.tree({"a.cpp": CODE}))
        self.assertEqual(status, 0, text)
        self.assertIn("4 ARCH_* setting(s)", text)

    def test_missing_row_fails_with_the_site(self):
        status, text = self.run_check(self.tree({"a.cpp": CODE + 'static int j = Helper("ARCH_NEW");\n'}))
        self.assertEqual(status, 1)
        self.assertIn("ARCH_NEW is read at", text)
        self.assertIn("a.cpp:12", text)
        self.assertIn("1 setting(s) undocumented", text)

    def test_stale_row_fails(self):
        status, text = self.run_check(self.tree({"a.cpp": CODE.replace('static int d = load("ARCH_DELTA", value);\n', "").replace(
            'static const char* e = u8"ARCH_DELTA";\n', "")}))
        self.assertEqual(status, 1)
        self.assertIn("ARCH_DELTA has a row", text)
        self.assertIn("1 stale", text)

    def test_names_outside_the_section_and_prose_are_not_rows(self):
        names = check_arch_settings.documented(self.tree({}) / "doc.md")
        self.assertEqual(names, {"ARCH_ALPHA", "ARCH_BETA", "ARCH_GAMMA", "ARCH_DELTA"})

    def test_name_built_from_a_prefix_fails(self):
        status, text = self.run_check(self.tree({"a.cpp": CODE + 'static auto k = std::string("ARCH_") + name;\n'}))
        self.assertEqual(status, 1)
        self.assertIn("builds an environment name from the literal 'ARCH_'", text)

    def test_tests_and_third_party_directories_are_skipped(self):
        files = {"a.cpp": CODE, "libs/tests/t.cpp": 'x("ARCH_ONLY_IN_TESTS");\n', "3rdparty/z.cpp": 'x("ARCH_THIRD");\n',
                 "libs/UnitTests.cpp": 'x("ARCH_UNIT");\n', "libs/Table.inc": 'x("ARCH_DELTA");\n'}
        status, text = self.run_check(self.tree(files))
        self.assertEqual(status, 0, text)

    def test_missing_section_is_an_error(self):
        status, text = self.run_check(self.tree({"a.cpp": CODE}, doc="# Nothing\n"))
        self.assertEqual(status, 1)
        self.assertIn("has no '## Settings of the arch build' section", text)

    def test_missing_root_is_an_error(self):
        out = io.StringIO()
        with contextlib.redirect_stderr(out):
            status = check_arch_settings.main(["--root", "no-such-directory"])
        self.assertEqual(status, 1)

    def test_list_prints_each_name_once(self):
        out = io.StringIO()
        root = self.tree({"a.cpp": CODE})
        with contextlib.redirect_stdout(out):
            status = check_arch_settings.main(["--root", str(root / "core"), "--doc", str(root / "doc.md"), "--list"])
        self.assertEqual(status, 0)
        self.assertEqual([line.split("\t")[0] for line in out.getvalue().splitlines()],
                         ["ARCH_ALPHA", "ARCH_BETA", "ARCH_DELTA", "ARCH_GAMMA"])


if __name__ == "__main__":
    unittest.main()
