"""Regressions for localization parity, Maya helpers, range compression, and hygiene."""
import ast
import importlib.util
import json
import math
import os
import re
import sys
import tempfile
import types
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / "src" / "Bake_Groups"
L10N_DIR = RUNTIME / "localization"
PLACEHOLDER_RE = re.compile(r"\{([a-zA-Z_][a-zA-Z0-9_]*)\}")


def _extract_placeholders(text):
    return set(PLACEHOLDER_RE.findall(str(text or "")))


def _make_ast_module(body):
    try:
        mod = ast.Module(body=body, type_ignores=[])
    except TypeError:  # Python 3.7
        mod = ast.Module(body=body)
    ast.fix_missing_locations(mod)
    return mod


class LocalizationParityTests(unittest.TestCase):
    def test_json_catalogs_have_identical_keys_and_placeholders(self):
        catalogs = {}
        for code in ("en", "zh-CN", "ja", "ru"):
            path = L10N_DIR / f"{code}.json"
            self.assertTrue(path.is_file(), f"Missing localization catalog: {path}")
            catalogs[code] = json.loads(path.read_text(encoding="utf-8-sig"))

        en_texts = catalogs["en"]["texts"]
        en_tips = catalogs["en"]["tooltips"]
        for code, data in catalogs.items():
            self.assertEqual(set(data["texts"].keys()), set(en_texts.keys()), f"texts mismatch in {code}")
            self.assertEqual(set(data["tooltips"].keys()), set(en_tips.keys()), f"tooltips mismatch in {code}")
            for key, value in data["texts"].items():
                self.assertTrue(str(value).strip(), f"Empty text for {code}:{key}")
                self.assertEqual(
                    _extract_placeholders(value),
                    _extract_placeholders(en_texts[key]),
                    f"Placeholder mismatch in {code}:{key}",
                )

    def test_inline_workflow_and_update_texts_cover_all_languages(self):
        spec = importlib.util.spec_from_file_location("bg_l10n_parity", RUNTIME / "bg_localization.py")
        qt_dummy = types.ModuleType("PySide6")
        qt_dummy.QtWidgets = types.SimpleNamespace(
            QPushButton=type("QPushButton", (), {}),
            QToolButton=type("QToolButton", (), {}),
            QCheckBox=type("QCheckBox", (), {}),
            QLabel=type("QLabel", (), {}),
            QLineEdit=type("QLineEdit", (), {}),
            QComboBox=type("QComboBox", (), {}),
            QMenu=type("QMenu", (), {}),
            QWidget=type("QWidget", (), {}),
        )
        qt_dummy.QtGui = types.SimpleNamespace(QAction=type("QAction", (), {}))
        qt_dummy.QtCore = types.SimpleNamespace(Qt=types.SimpleNamespace(ToolTipRole=0))
        old_qt = sys.modules.get("PySide6")
        sys.modules["PySide6"] = qt_dummy
        try:
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
        finally:
            if old_qt is None:
                sys.modules.pop("PySide6", None)
            else:
                sys.modules["PySide6"] = old_qt

        for table_name in ("_WORKFLOW_TEXTS", "_UPDATE_TEXTS"):
            table = getattr(module, table_name)
            en_map = table["en"]
            for code in ("en", "zh-CN", "ja", "ru"):
                self.assertIn(code, table, f"{table_name} missing {code}")
                self.assertEqual(set(table[code].keys()), set(en_map.keys()), f"{table_name}[{code}] keys mismatch")
                for key, value in table[code].items():
                    self.assertTrue(str(value).strip(), f"Empty entry in {table_name}[{code}][{key}]")
                    self.assertEqual(
                        _extract_placeholders(value),
                        _extract_placeholders(en_map[key]),
                        f"Placeholder mismatch in {table_name}[{code}][{key}]",
                    )


class HelperOptimizationTests(unittest.TestCase):
    def test_compress_vertex_ranges(self):
        tree = ast.parse((RUNTIME / "bg_final_export.py").read_text(encoding="utf-8-sig"))
        cls = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "FinalExportProcessor")
        method = next(
            node for node in cls.body
            if isinstance(node, ast.FunctionDef) and node.name == "_compress_vertex_ranges"
        )
        mod = _make_ast_module([method])
        ns = {}
        exec(compile(mod, "bg_final_export.py", "exec"), ns)
        compress = ns["_compress_vertex_ranges"]

        self.assertEqual(compress("meshShape", []), [])
        self.assertEqual(compress("meshShape", [5]), ["meshShape.vtx[5]"])
        self.assertEqual(
            compress("meshShape", [3, 1, 2, 0, 7, 8, 12, 2]),
            ["meshShape.vtx[0:3]", "meshShape.vtx[7:8]", "meshShape.vtx[12]"],
        )

    def test_is_descendant_of_uses_exact_dag_prefix(self):
        fake_paths = {
            "root": "|root",
            "child": "|root|child",
            "deep": "|root|child|mesh",
            "sibling": "|root_other|mesh",
        }
        fake_cmds = types.SimpleNamespace(
            objExists=lambda name: name in fake_paths,
            ls=lambda name, long=True: [fake_paths[name]] if name in fake_paths else [],
            listRelatives=lambda *a, **kw: (_ for _ in ()).throw(AssertionError("should not enumerate descendants")),
        )
        tree = ast.parse((RUNTIME / "bg_core.py").read_text(encoding="utf-8-sig"))
        cls = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "MayaCore")
        method = next(
            node for node in cls.body
            if isinstance(node, ast.FunctionDef) and node.name == "is_descendant_of"
        )
        mod = _make_ast_module([method])
        ns = {"cmds": fake_cmds}
        exec(compile(mod, "bg_core.py", "exec"), ns)
        is_desc = ns["is_descendant_of"]

        self.assertTrue(is_desc("child", "root"))
        self.assertTrue(is_desc("deep", "root"))
        self.assertFalse(is_desc("root", "root"))
        self.assertFalse(is_desc("sibling", "root"))
        self.assertFalse(is_desc("missing", "root"))

    def test_cage_surface_probe_supports_intersector_and_aabb_distance(self):
        class FakePoint:
            def __init__(self, x, y, z):
                self.x, self.y, self.z = float(x), float(y), float(z)

            def __mul__(self, offset):
                return FakePoint(self.x + offset, self.y, self.z)

        class FakeMatrix:
            def __init__(self, shift):
                self.shift = shift

            def inverse(self):
                return -self.shift

        class FakeHit:
            def __init__(self, point, face):
                self.point = point
                self.face = face

        class FakeIntersector:
            def __init__(self):
                self.created = False

            def create(self, node):
                self.created = True

            def getClosestPoint(self, local_point):
                return FakeHit(FakePoint(local_point.x, local_point.y, 0.0), 7)

        class FakeBBox:
            def __init__(self):
                self.min = FakePoint(-1.0, -1.0, -1.0)
                self.max = FakePoint(1.0, 1.0, 1.0)

            def transformUsing(self, matrix):
                self.min = FakePoint(self.min.x + matrix.shift, self.min.y, self.min.z)
                self.max = FakePoint(self.max.x + matrix.shift, self.max.y, self.max.z)

        class FakeDag:
            def extendToShape(self):
                return None

            def inclusiveMatrix(self):
                return FakeMatrix(10.0)

            def node(self):
                return object()

        class FakeSel:
            def add(self, node):
                return None

            def getDagPath(self, idx):
                return FakeDag()

        fake_om = types.SimpleNamespace(
            MSelectionList=FakeSel,
            MFnMesh=lambda dag: types.SimpleNamespace(dag=dag),
            MFnDagNode=lambda dag: types.SimpleNamespace(boundingBox=FakeBBox()),
            MMeshIntersector=FakeIntersector,
            MPoint=lambda pt: FakePoint(pt.x, pt.y, pt.z),
            MSpace=types.SimpleNamespace(kWorld=1),
        )
        # Monkey-patch FakePoint.__mul__ to accept FakeMatrix too.
        orig_mul = FakePoint.__mul__
        FakePoint.__mul__ = lambda self, other: orig_mul(self, other.shift if isinstance(other, FakeMatrix) else other)

        tree = ast.parse((RUNTIME / "bg_cage.py").read_text(encoding="utf-8-sig"))
        selected = [node for node in tree.body if isinstance(node, (ast.ClassDef, ast.FunctionDef))]
        ns = {"om": fake_om, "math": math, "cmds": types.SimpleNamespace(), "CAGE_SUFFIX": "_cage"}
        exec(compile(_make_ast_module(selected), "bg_cage.py", "exec"), ns)
        mgr = ns["CageManager"]

        probe = mgr._build_surface_probe("hp_mesh")
        self.assertIsNotNone(probe["intersector"])
        self.assertEqual(probe["bmin"], (9.0, -1.0, -1.0))
        self.assertEqual(probe["bmax"], (11.0, 1.0, 1.0))
        self.assertAlmostEqual(mgr._probe_aabb_distance_sq(probe, FakePoint(14.0, 0.0, 0.0)), 9.0)
        closest, face = mgr._probe_closest_world(probe, FakePoint(10.5, 0.25, 3.0))
        self.assertEqual(face, 7)
        self.assertAlmostEqual(closest.x, 10.5)
        self.assertAlmostEqual(closest.y, 0.25)
        self.assertAlmostEqual(closest.z, 0.0)

    def test_installer_shelf_command_closes_launcher_before_exec(self):
        installer_path = ROOT / "installer" / "安装到Maya.py"
        spec = importlib.util.spec_from_file_location("installer_shelf_test", installer_path)
        installer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(installer)
        cmd = installer._shelf_command()
        tree = ast.parse(cmd)
        # Ensure exec(...) is NOT nested inside a `with open(...)` block; on Windows
        # keeping launcher.py open while exec runs blocks os.replace() during updates.
        for node in ast.walk(tree):
            if isinstance(node, ast.With):
                for inner in ast.walk(node):
                    if isinstance(inner, ast.Call) and isinstance(inner.func, ast.Name):
                        self.assertNotEqual(
                            inner.func.id,
                            "exec",
                            "Shelf command must close launcher.py before calling exec()",
                        )

    def test_no_bare_except_clauses_in_runtime_python(self):
        bare = []
        for path in sorted(RUNTIME.rglob("*.py")):
            tree = ast.parse(path.read_text(encoding="utf-8-sig"), filename=str(path))
            for node in ast.walk(tree):
                if isinstance(node, ast.ExceptHandler) and node.type is None:
                    bare.append(f"{path.name}:{node.lineno}")
        self.assertEqual(bare, [], f"Bare except clauses found: {bare}")

    def test_asset_based_subgroup_renaming_and_final_prefix_no_duplication(self):
        tree = ast.parse((RUNTIME / "bg_mixins.py").read_text(encoding="utf-8-sig"))
        cls = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "HPAnalysisMixin")
        methods = [
            node for node in cls.body
            if isinstance(node, ast.FunctionDef)
            and node.name in ("_asset_subgroup_base", "_rename_groups_by_asset_base")
        ]
        harness = ast.ClassDef(
            name="NamingHarness",
            bases=[ast.Name(id="object", ctx=ast.Load())],
            keywords=[],
            body=methods,
            decorator_list=[],
        )
        ns = {"re": re}
        exec(compile(_make_ast_module([harness]), "bg_mixins.py", "exec"), ns)
        H = ns["NamingHarness"]

        raw_groups = {
            "Bolts_008": [{"name": "hp1"}],
            "ZBrush_Medium_001": [{"name": "hp2"}],
            "Wires_002": [{"name": "hp3"}],
        }
        renamed = H._rename_groups_by_asset_base(
            {"base": "Weapon"}, raw_groups, locked_subgroups=["Weapon_002"]
        )
        self.assertEqual(list(renamed.keys()), ["Weapon_001", "Weapon_003", "Weapon_004"])
        self.assertEqual(renamed["Weapon_001"], [{"name": "hp1"}])
        self.assertEqual(renamed["Weapon_003"], [{"name": "hp3"}])
        self.assertEqual(renamed["Weapon_004"], [{"name": "hp2"}])

        # Verify final_prefix does not duplicate asset base in final export names.
        fg_tree = ast.parse((RUNTIME / "bg_final_groups.py").read_text(encoding="utf-8-sig"))
        fp_node = next(
            node for node in fg_tree.body
            if isinstance(node, ast.FunctionDef) and node.name == "final_prefix"
        )
        fg_ns = {}
        exec(compile(_make_ast_module([fp_node]), "bg_final_groups.py", "exec"), fg_ns)
        final_prefix = fg_ns["final_prefix"]
        self.assertEqual(final_prefix("Weapon", "Weapon_001"), "Weapon_001")
        self.assertEqual(final_prefix("Asset", "panel_high_detail"), "Asset_panel_high_detail")
        self.assertEqual(final_prefix("Asset", "Asset"), "Asset")

    def test_removed_ui_sections_are_not_built_in_init_ui(self):
        source = (RUNTIME / "bg_main_window.py").read_text(encoding="utf-8-sig")
        tree = ast.parse(source)
        cls = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "BakeManagerUI")
        init_ui = next(node for node in cls.body if isinstance(node, ast.FunctionDef) and node.name == "init_ui")
        lines = source.splitlines()
        init_src = "\n".join(lines[init_ui.lineno - 1:init_ui.end_lineno])
        for removed in (
            "Preparation Tools",
            "btn_combine_mesh",
            "btn_separate_mesh",
            "btn_find_zbrush",
            "btn_check_before_analyze",
            "cb_color_subgroups",
            "cb_keep_hp_structure",
            "btn_fs",
            "btn_add",
        ):
            self.assertNotIn(removed, init_src, f"Removed UI control still in init_ui: {removed}")

    def test_run_hp_analysis_does_not_prompt_pre_analysis_check(self):
        source = (RUNTIME / "bg_mixins.py").read_text(encoding="utf-8-sig")
        tree = ast.parse(source)
        cls = next(node for node in tree.body if isinstance(node, ast.ClassDef) and node.name == "HPAnalysisMixin")
        fn = next(node for node in cls.body if isinstance(node, ast.FunctionDef) and node.name == "run_hp_analysis")
        lines = source.splitlines()
        fn_src = "\n".join(lines[fn.lineno - 1:fn.end_lineno])
        for token in (
            "Structure Not Checked",
            "run_pre_analysis_checks",
            "_chapter_is_pre_checked",
            "Check Now",
        ):
            self.assertNotIn(token, fn_src, f"Pre-analysis check prompt still present in run_hp_analysis: {token}")

    def test_updater_download_retries_transient_timeout(self):
        from unittest import mock

        spec = importlib.util.spec_from_file_location("bg_update_retry_test", RUNTIME / "bg_update.py")
        updater = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(updater)

        ok_response = mock.MagicMock()
        ok_response.__enter__.return_value = ok_response
        ok_response.geturl.return_value = updater.API_URL
        ok_response.headers = {}
        ok_response.read.side_effect = [b'{"ok": true}', b""]

        opener = mock.Mock()
        opener.open.side_effect = [TimeoutError("timed out"), ok_response]

        with mock.patch.object(updater.request, "build_opener", return_value=opener), \
                mock.patch.object(updater, "DOWNLOAD_RETRY_DELAY", 0.0):
            payload = updater._download(updater.API_URL)
        self.assertEqual(payload, b'{"ok": true}')
        self.assertEqual(opener.open.call_count, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
