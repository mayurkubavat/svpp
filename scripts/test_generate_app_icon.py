"""Check macOS asset catalog inputs without requiring Xcode or iconutil."""

import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

if __package__:
    from . import generate_app_icon as icons
else:
    import generate_app_icon as icons


class AppIconTest(unittest.TestCase):
    """Unit tests for macOS ``AppIcon.appiconset`` generation."""

    def setUp(self):
        """Create an isolated temporary directory for generated icon catalog outputs."""
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.catalog = root / "Assets.xcassets" / "AppIcon.appiconset"
        self.script = str(root / "scripts" / "generate_app_icon.py")

    def generate(self, *options):
        """Invoke ``generate_app_icon.main`` with mocked rasterizer and return calls."""
        with (
            patch.object(icons, "__file__", self.script),
            patch("sys.argv", [self.script, "--appiconset", str(self.catalog), *options]),
            patch.object(icons, "build_icns") as icns,
            patch.object(icons, "render_png") as render,
        ):
            self.assertEqual(icons.main(), 0)
            icns.assert_not_called()
            return render.call_args_list

    def test_catalog_matches_rendered_slots(self):
        """Verify Contents.json entries match all 10 rendered macOS icon sizes."""
        calls = self.generate()
        manifest = json.loads((self.catalog / "Contents.json").read_text())
        expected = {}
        for size in (16, 32, 128, 256, 512):
            for scale in (1, 2):
                suffix = "@2x" if scale == 2 else ""
                name = f"icon_{size}x{size}{suffix}.png"
                expected[name] = ("mac", f"{size}x{size}", f"{scale}x", size * scale)
        self.assertEqual(len(calls), 10)
        self.assertEqual(len(manifest["images"]), 10)
        rendered = {call.args[1]: call.args[2] for call in calls}
        for item in manifest["images"]:
            name = item["filename"]
            self.assertEqual(
                (item["idiom"], item["size"], item["scale"], rendered[self.catalog / name]),
                expected.pop(name),
            )
        self.assertFalse(expected)

    def test_svg_only_skips_catalog(self):
        """Verify ``--svg-only`` skips PNG rasterization and appiconset creation."""
        self.assertEqual(self.generate("--svg-only"), [])
        self.assertFalse(self.catalog.exists())


if __name__ == "__main__":
    unittest.main()
