# SPDX-License-Identifier: GPL-3.0-only
"""Host regression tests for the GCC sidecar stack audit."""
from pathlib import Path
import tempfile
import unittest

from check_stack import Graph, worst_chain


class StackTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.build = Path(scratch.name)

    def unit(self, unit, functions, calls):
        # GCC .ci embeds the frame beside the symbol. .su uses source and name.
        lines = [f'graph: {{ title: "{unit}"']
        usage = []
        (self.build / f"{unit}.o").touch()
        for symbol, name, size, kind in functions:
            location = f"{unit}:{len(usage) + 1}:1"
            lines.append(f'node: {{ title: "{symbol}" label: "{name}\\n{location}\\n{size} bytes ({kind})" }}')
            usage.append(f"{location}:{name}\t{size}\t{kind}")
        for caller, child in calls:
            lines.append(f'edge: {{ sourcename: "{caller}" targetname: "{child}" }}')
        (self.build / f"{unit}.ci").write_text("\n".join(lines + ["}"]), encoding="utf-8")
        (self.build / f"{unit}.su").write_text("\n".join(usage), encoding="utf-8")

    def test_longest_chain_crosses_translation_units_and_uses_path_margin(self):
        self.unit("task.cpp", [
            ("entry", "void entry()", 700, "static"),
            ("task.cpp:local", "void local()", 300, "static"),
        ], [("entry", "task.cpp:local"), ("entry", "remote")])
        self.unit("remote.cpp", [
            ("remote", "void remote()", 200, "static"),
            ("remote.cpp:local", "void local()", 150, "static"),
        ], [("remote", "remote.cpp:local"), ("remote.cpp:local", "fopen")])
        graph = Graph.load(self.build)
        peak, issues = worst_chain(graph, graph.select("void entry("))
        self.assertEqual(issues, [])
        self.assertEqual(peak.chain, ("void entry()", "void remote()", "void local()", "fopen"))
        self.assertEqual((peak.frames, peak.margin, peak.total), (1050, 2304, 3354))

    def test_checks_nonwinning_branches_for_invalid_frames_and_cycles(self):
        self.unit("task.cpp", [
            ("entry", "void entry()", 100, "static"),
            ("large", "void large()", 2000, "static"),
            ("vla", "void vla()", 16, "dynamic"),
            ("bounded", "void bounded()", 32, "dynamic,bounded"),
        ], [("entry", "large"), ("entry", "vla"), ("entry", "bounded"),
            ("vla", "bounded"), ("bounded", "vla")])
        graph = Graph.load(self.build)
        peak, issues = worst_chain(graph, graph.select("void entry("))
        self.assertEqual(peak.frames, 2100)
        self.assertEqual(len(issues), 3)
        self.assertTrue(any("recursion:" in issue for issue in issues))
        self.assertTrue(any("dynamic stack frame" in issue for issue in issues))
        self.assertTrue(any("dynamic bounded stack frame" in issue for issue in issues))

    def test_uses_aliased_constructor_body(self):
        self.unit("task.cpp", [
            ("entry", "void entry()", 64, "static"),
            ("_ZN1XC2Ev", "X::X()", 96, "static"),
        ], [("entry", "_ZN1XC1Ev")])
        graph = Graph.load(self.build)
        peak, issues = worst_chain(graph, graph.select("void entry("))
        self.assertEqual((peak.total, issues), (160, []))

    def test_counts_reviewed_json_recursion(self):
        self.unit("task.cpp", [
            ("entry", "void entry()", 64, "static"),
            ("clear", "void ArduinoJson::detail::VariantData::clear()", 32, "static"),
        ], [("entry", "clear"), ("clear", "clear")])
        graph = Graph.load(self.build)
        peak, issues = worst_chain(graph, graph.select("void entry("))
        self.assertEqual((peak.total, issues), (448, []))

    def test_missing_sidecar_fails(self):
        (self.build / "task.cpp.o").touch()
        with self.assertRaisesRegex(ValueError, "Missing GCC sidecars"):
            Graph.load(self.build)


if __name__ == "__main__":
    unittest.main()
