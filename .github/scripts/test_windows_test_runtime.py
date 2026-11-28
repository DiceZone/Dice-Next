import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import windows_test_runtime as cache


class WindowsTestRuntimeTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.runtime = self.root / "build/tests/Release"
        self.bundle = self.root / "bundle"
        self.target = self.root / "fresh/tests/Release"
        for name in cache.REQUIRED | {"example.dll", "lib/curl/ssl.dll", "tests.pdb"}:
            path = self.runtime / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode())

    def test_roundtrip_restores_all_runtimes_without_link_intermediates(self):
        cache.pack(self.runtime, self.bundle)
        self.target.mkdir(parents=True)  # Visual Studio may create an empty target dir.
        cache.install(self.bundle, self.target)
        self.assertFalse((self.target / "tests.pdb").exists())
        for name in cache.REQUIRED | {"example.dll", "lib/curl/ssl.dll"}:
            self.assertEqual((self.target / name).read_bytes(), name.encode())

    def test_reject_incomplete_build(self):
        (self.runtime / "dice-next-mcp-probe.exe").unlink()
        with self.assertRaises(ValueError):
            cache.pack(self.runtime, self.bundle)

    def test_corrupt_or_partial_restore_leaves_fresh_build_untouched(self):
        cache.pack(self.runtime, self.bundle)
        dll = self.bundle / "runtime/example.dll"
        dll.write_bytes(b"changed")
        with self.assertRaises(ValueError):
            cache.install(self.bundle, self.target)
        dll.unlink()
        with self.assertRaises(ValueError):
            cache.install(self.bundle, self.target)
        self.assertFalse(self.target.exists())

    def test_key_covers_actual_inputs_not_run_number_or_package_order(self):
        metadata = self.root / "main/server/build/CMakeFiles/4.2"
        metadata.mkdir(parents=True)
        for lang in ("C", "CXX"):
            (metadata / f"CMake{lang}Compiler.cmake").write_text("compiler A")
        status = self.root / "vcpkg/installed/vcpkg/status"
        status.parent.mkdir(parents=True)
        status.write_text("Package: a\nAbi: 1\n\nPackage: b\nAbi: 2\n")
        env = dict(ImageVersion="20261129", ImageOS="win22", RUNNER_ARCH="X64", TEST_TRIPLET="x64-windows")
        revisions = {repo: "same" for repo in ("main", *cache.REPOS)}

        def git(argv, **kwargs):
            return revisions[Path(argv[2]).name]

        with patch.object(cache.subprocess, "check_output", side_effect=git):
            key = cache.cache_key(self.root, env)
            status.write_text("Package: b\nAbi: 2\n\nPackage: a\nAbi: 1\n")
            self.assertEqual(cache.cache_key(self.root, dict(env, GITHUB_RUN_ID="99")), key)
            for name in revisions:
                with self.subTest(repository=name):
                    revisions[name] = "new"
                    self.assertNotEqual(cache.cache_key(self.root, env), key)
                    revisions[name] = "same"
            for name in env:
                self.assertNotEqual(cache.cache_key(self.root, dict(env, **{name: "new"})), key)
            (metadata / "CMakeCXXCompiler.cmake").write_text("compiler B")
            self.assertNotEqual(cache.cache_key(self.root, env), key)
            (metadata / "CMakeCXXCompiler.cmake").write_text("compiler A")
            status.write_text("Package: a\nAbi: 3")
            self.assertNotEqual(cache.cache_key(self.root, env), key)

    def test_release_always_runs_ctest_and_never_waits_for_prewarm(self):
        github = Path(__file__).resolve().parents[1]
        release = (github / "workflows/release.yml").read_text(encoding="utf-8")
        backend = release.split("  backend-tests:\n", 1)[1].split("  webui:\n", 1)[0]
        self.assertNotIn("needs:", backend)
        self.assertLess(backend.index("actions/windows-test-runtime"), backend.index("Run backend tests"))
        run_tests = backend.split("- name: Run backend tests", 1)[1].split("      - ", 1)[0]
        self.assertNotIn("if:", run_tests)
        self.assertIn("--no-tests=error", run_tests)
        prewarm = (github / "workflows/prewarm-windows-tests.yml").read_text(encoding="utf-8")
        self.assertIn("branches: [main]", prewarm)
        self.assertNotIn("pull_request", prewarm)
        self.assertIn("actions/windows-test-runtime", prewarm)
        action = (github / "actions/windows-test-runtime/action.yml").read_text(encoding="utf-8")
        self.assertNotIn("restore-keys:", action)
        self.assertIn("if: steps.install.outcome != 'success'", action)
