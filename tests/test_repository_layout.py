"""Repository-layout contract checks.

The repository root is a contributor-facing surface, not a scratch directory. These
offline checks fail when a forwarding shim or launcher returns to the root, when a moved
document/asset is duplicated, or when a first-party module imports a module by the bare
root name that no longer exists there.

Standard-library only so it can run in CI without the emulation dependencies.
"""
import re
import unittest
from pathlib import Path
from tests.doc_pins import doc_pin  # doc/source-text pins run with PRISM_DOC_TESTS=1

ROOT = Path(__file__).resolve().parents[1]

REMOVED_ROOT_SHIMS = (
    "analyze_hardware_drivers.py",
    "backup_camera.py",
    "check_camera.py",
    "cxd90045_gui_runner.py",
    "cxd90045_hle_emulator.py",
    "firmware_analyzer.py",
    "sony_gui_simulator.py",
    "test_authentic_screens.py",
    "unpack_firmware.py",
)

MOVED_LAUNCHERS = {
    "launch_cinema_mpv.bat": ("scripts", "%~dp0..\\artifacts"),
    "launch_cinemahud_android.ps1": ("scripts", "Split-Path -Parent $PSScriptRoot"),
    "launch_cinemahud_ptp.bat": ("scripts", 'cd /d "%~dp0.."'),
    "run_film_sim_studio.bat": ("scripts", "%~dp0..\\tools\\film_sim_studio.py"),
    "start_camera_shell.bat": ("scripts", '%~dp0..\\tools\\cam_live_terminal.py'),
    "launch_custom_os_kernel.bat": ("scripts", 'cd /d "%~dp0.."'),
    "launch_custom_os_liveview.bat": ("scripts", 'cd /d "%~dp0.."'),
}

# Top-level layout (docs/LAYOUT_MIGRATION.md): products in apps/, emulators in
# emulators/, preserved research in research/. Old top-level homes must not return.
TOP_LEVEL_DIRECTORIES = (
    ".github", "apps", "containers", "docs", "emulators", "installer", "mods", "research", "scripts", "src", "tests", "tools",
)
ALLOWED_ROOT_FILES = (
    ".gitattributes",
    ".gitignore",
    ".mcp.json.example",
    ".stignore",
    "AGENTS.md",
    "CLAUDE.md",
    "CONTRIBUTING.md",
    "LICENSE",
    "README.md",
    "check.toml",  # fork only (markwhat1/prism-research): /core:check config, spec #65
    "project_paths.py",
    "pyproject.toml",
    "requirements-gui.txt",
    "requirements-tools.txt",
    "requirements.txt",
)
MOVED_DIRECTORIES = {
    "qemu-a6400": "emulators/qemu-a6400",
    "qemu-a6700": "emulators/qemu-a6700",
    "qemu-a7c": "emulators/qemu-a7c",
    "isp-studio": "apps/isp-studio",
    "a6400-lut-converter": "apps/lut-converter",
    "camera-daemon": "apps/camera-daemon",
    "android": "apps/android",
    "legacy": "research/legacy",
    "probes": "research/probes",
    "reports": "research/reports",
    "assets": "research/reference",
}

MOVED_ASSETS = (
    "docs/images/status.png",
    "docs/images/status_a6400.png",
    "docs/UVC_HANDOVER_PLAN.md",
)

SCANNED_DIRECTORIES = ("src", "tools", "tests", "research/legacy")


def _read(path):
    return path.read_text(encoding="utf-8").replace("\r\n", "\n")


class TestRootDirectory(unittest.TestCase):
    def test_forwarding_shims_are_gone(self):
        for name in REMOVED_ROOT_SHIMS:
            self.assertFalse(
                (ROOT / name).exists(),
                f"{name} is a removed forwarding shim; launch the implementation as a module instead",
            )

    def test_project_paths_stays_at_root(self):
        self.assertTrue((ROOT / "project_paths.py").is_file())

    @doc_pin
    def test_standard_project_files_exist(self):
        for name in ("README.md", "LICENSE", "CONTRIBUTING.md", "AGENTS.md", "pyproject.toml",
                     "requirements.txt", ".gitignore"):
            self.assertTrue((ROOT / name).is_file(), f"missing standard root file: {name}")
        for exact in ("AGENTS.md", "CONTRIBUTING.md"):
            self.assertTrue(
                self._tracked_under(exact),
                f"{exact} must be tracked with exact lowercase .md extension",
            )

    def test_core_directories_exist(self):
        for name in TOP_LEVEL_DIRECTORIES:
            self.assertTrue((ROOT / name).is_dir(), f"missing core directory: {name}")

    def test_moved_directories_live_in_their_group(self):
        for old, new in MOVED_DIRECTORIES.items():
            # Tracked but hidden by a sparse checkout still counts (split layout, A6700_SESSION_SETUP 0).
            self.assertTrue((ROOT / new).is_dir() or self._tracked_under(new), f"missing {new}")
            self.assertFalse(self._tracked_under(old),
                             f"{old}/ moved to {new}/; do not recreate it at the root")

    def test_tracked_root_entries_match_allowlist(self):
        import subprocess
        out = subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, timeout=30)
        if out.returncode != 0:
            self.skipTest("git ls-files unavailable")
        allowed_dirs = set(TOP_LEVEL_DIRECTORIES)
        allowed_files = set(ALLOWED_ROOT_FILES)
        unexpected = []
        for rel in out.stdout.splitlines():
            if not rel:
                continue
            top = rel.split("/", 1)[0]
            if "/" in rel:
                if top not in allowed_dirs:
                    unexpected.append(f"{top}/ (place emulators under emulators/, apps under apps/, research under research/)")
            else:
                if top not in allowed_files:
                    unexpected.append(top)
        self.assertEqual(
            sorted(set(unexpected)),
            [],
            "Unexpected tracked entries in repository root; keep root clean and place new emulators under emulators/",
        )

    @staticmethod
    def _tracked_under(relative):
        import subprocess
        try:
            out = subprocess.run(["git", "ls-files", "--", relative], cwd=ROOT,
                                 capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.SubprocessError):
            return False
        return bool(out.stdout.strip())


class TestLaunchers(unittest.TestCase):
    def test_launchers_live_in_scripts(self):
        for name in MOVED_LAUNCHERS:
            self.assertFalse((ROOT / name).exists(), f"{name} must not sit in the repository root")
            self.assertTrue((ROOT / "scripts" / name).is_file(), f"missing scripts/{name}")

    def test_launchers_resolve_the_repository_root(self):
        for name, (_directory, marker) in MOVED_LAUNCHERS.items():
            text = _read(ROOT / "scripts" / name)
            self.assertIn(marker, text, f"{name} does not resolve paths from its own location")

    def test_no_launcher_depends_on_the_callers_cwd(self):
        for name in MOVED_LAUNCHERS:
            text = _read(ROOT / "scripts" / name)
            self.assertNotIn('"%~dp0venv', text, name)
            self.assertNotIn('"%~dp0artifacts', text, name)


class TestPosixLaunchers(unittest.TestCase):
    """Every Windows script in scripts/ has a macOS/Linux .sh counterpart beside it."""

    def test_each_windows_script_has_a_posix_counterpart(self):
        scripts = ROOT / "scripts"
        for windows in sorted([*scripts.glob("*.bat"), *scripts.glob("*.ps1")]):
            posix = windows.with_suffix(".sh")
            self.assertTrue(posix.is_file(), f"missing scripts/{posix.name} for {windows.name}")

    def test_posix_launchers_resolve_the_repository_root(self):
        for path in sorted((ROOT / "scripts").glob("*.sh")):
            if path.name in ("_common.sh", "setup_arm_toolchain.sh"):
                continue
            text = _read(path)
            self.assertTrue(text.startswith("#!/usr/bin/env bash\n"), path.name)
            self.assertIn('source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/_common.sh"', text, path.name)
            self.assertNotIn("\r\n", text, f"{path.name} must use LF line endings")

class TestMovedAssets(unittest.TestCase):
    def test_assets_live_under_docs(self):
        for relative in MOVED_ASSETS:
            self.assertTrue((ROOT / relative).is_file(), f"missing moved asset: {relative}")
            name = Path(relative).name
            self.assertFalse((ROOT / name).exists(), f"{name} must not be duplicated at the root")

    def test_status_png_writer_targets_docs_images(self):
        text = _read(ROOT / "tools" / "research" / "generate_status_image.py")
        self.assertIn('"docs" / "images" / "status_a6400.png"', text)
        self.assertNotIn('ROOT / "status_a6400.png"', text)


class TestNoBareShimImports(unittest.TestCase):
    """A first-party module must never import a removed shim by its bare root name."""

    def test_no_bare_shim_imports(self):
        modules = "|".join(re.escape(Path(name).stem) for name in REMOVED_ROOT_SHIMS)
        pattern = re.compile(rf"^\s*(?:from|import)\s+(?:{modules})\b")
        offenders = []
        for directory in SCANNED_DIRECTORIES:
            for path in sorted((ROOT / directory).rglob("*.py")):
                if "__pycache__" in path.parts:
                    continue
                for number, line in enumerate(_read(path).splitlines(), start=1):
                    if pattern.match(line):
                        offenders.append(f"{path.relative_to(ROOT)}:{number}: {line.strip()}")
        self.assertEqual(offenders, [], "bare import of a removed root shim:\n" + "\n".join(offenders))


class TestDocumentationEntryPoints(unittest.TestCase):
    @doc_pin
    def test_contributor_guides_exist(self):
        for relative in (
            "docs/ADDING_A_BIONZX_CAMERA.md",
            "docs/CONTRIBUTING_UVC_PTP.md",
            "docs/UVC_PTP_STATUS.md",
            "docs/REPOSITORY.md",
            "docs/images/research-status.svg",
        ):
            self.assertTrue((ROOT / relative).is_file(), f"missing contributor document: {relative}")

    @doc_pin
    def test_readme_links_the_multi_device_guide(self):
        readme = _read(ROOT / "README.md")
        self.assertIn("docs/ADDING_A_BIONZX_CAMERA.md", readme)
        self.assertIn("docs/CONTRIBUTING_UVC_PTP.md", readme)
        self.assertIn("docs/images/research-status.svg", readme)

    def test_ci_workflow_runs_the_structural_checks(self):
        workflow = _read(ROOT / ".github" / "workflows" / "ci.yml")
        ci_runner = _read(ROOT / "tools" / "research" / "ci_check.py")
        self.assertIn("tools.research.ci_check", workflow)
        for test_module in (
            "tests.test_repository_layout",
            "tests.test_target_profiles",
            "tests.test_research_status_sync",
            "tests.test_research_status_dashboard",
            "tests.test_agents_md_archive_integrity",
            "tests.test_ci_check",
        ):
            self.assertIn(test_module, ci_runner)

    @doc_pin
    def test_ci_templates_and_runner_exist(self):
        for relative in (
            "tools/research/ci_check.py",
            ".github/ISSUE_TEMPLATE/new-camera-body.yml",
            ".github/pull_request_template.md",
        ):
            self.assertTrue((ROOT / relative).is_file(), f"missing CI file: {relative}")


if __name__ == "__main__":
    unittest.main()
