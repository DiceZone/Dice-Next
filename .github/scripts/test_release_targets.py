"""Keep selective packaging builds from dropping required executables."""
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest


class ReleaseTargetsTests(unittest.TestCase):
    def test_windows_zip_regression_runs_before_packaging(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        windows = workflow.split("  windows:", 1)[1].split("  macos-arm64:", 1)[0]
        self.assertLess(windows.index("run: ./tools/test-release-zip.ps1"),
                        windows.index("- name: Package"))

    def test_every_platform_checks_the_actual_package_before_upload(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        for job, following in (("linux", "windows"), ("windows", "macos-arm64"),
                               ("macos-arm64", "release")):
            with self.subTest(job=job):
                steps = workflow.split(f"  {job}:", 1)[1].split(f"  {following}:", 1)[0]
                smoke = steps.index("node tools/test-webui-package.mjs release")
                self.assertLess(steps.index("- name: Package"), smoke)
                self.assertLess(smoke, steps.index("uses: actions/upload-artifact@v4"))
                self.assertIn("uses: actions/setup-node@", steps[:smoke])

    def test_android_apk_is_uploaded_without_a_zip_wrapper(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        android = workflow.split("  android:", 1)[1].split("  release:", 1)[0]
        self.assertIn("uses: actions/upload-artifact@v7", android)
        self.assertIn("archive: false", android)
        self.assertIn("path: main/release/DiceNext-android.apk", android)
        release = workflow.split("  release:", 1)[1]
        self.assertIn("uses: actions/download-artifact@v8", release)
        self.assertIn("artifacts/DiceNext-android-arm64/*.apk", release)

    def test_signed_apk_gets_the_same_version_and_build_as_the_release_tag(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        release = (root / ".github/workflows/release.yml").read_text(encoding="utf-8").split("  release:\n", 1)[1]

        def shell_step(name):
            step = release.split(f"      - name: {name}\n", 1)[1].split("\n      - ", 1)[0]
            return textwrap.dedent(step.split("        run: |\n", 1)[1])

        git_bash = pathlib.Path("C:/Program Files/Git/bin/bash.exe")
        bash = str(git_bash) if git_bash.is_file() else shutil.which("bash")
        self.assertIsNotNone(bash, "Release steps require bash")
        with tempfile.TemporaryDirectory() as temp:
            workspace = pathlib.Path(temp)
            server = workspace / "server"
            server.mkdir()
            (server / "CMakeLists.txt").write_text("project(dice-next-server VERSION 3.2.1)\n")
            (server / "build_counter.txt").write_text("3.2:1000\n")
            artifacts = workspace / "artifacts"
            artifacts.mkdir()
            (artifacts / "DiceNext-android.apk").write_bytes(b"signed-apk")
            for platform in ("linux-amd64", "linux-arm64", "macos-arm64", "windows-amd64", "windows-arm64"):
                directory = artifacts / f"DiceNext-{platform}"
                directory.mkdir()
                (directory / ("app.zip" if platform.startswith("windows") else "app.tar.gz")).touch()
            subprocess.run([bash, "-c", 'export GITHUB_OUTPUT=build.outputs\n' + shell_step("Calculate release build number")],
                           cwd=temp, check=True)
            outputs = dict(line.split("=", 1) for line in (workspace / "build.outputs").read_text().splitlines())
            self.assertEqual(outputs["tag"], "v3.2.1-beta.1001")
            self.assertEqual(outputs["apk_name"], "DiceNext-beta-3.2.1-1001.apk")
            verify = shell_step("Verify release assets").replace("${{ needs.android.result }}", "success")
            subprocess.run([bash, "-c", verify], cwd=temp, check=True, env={**os.environ, "APK_NAME": outputs["apk_name"]})
            published, = artifacts.rglob("*.apk")
            self.assertEqual(published.name, outputs["apk_name"])
            self.assertEqual(published.read_bytes(), b"signed-apk")

    def test_macos_builds_manager_core_and_mcp_probe(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        macos = workflow.split("  macos-arm64:", 1)[1].split("  release:", 1)[0]
        command = re.search(r"cmake --build server/build --target (.*?) --parallel", macos)
        self.assertIsNotNone(command)
        self.assertTrue({"dice-next-server", "dice-next-launcher", "dice-next-mcp-probe"}
                        <= set(command.group(1).split()))


if __name__ == "__main__":
    unittest.main()
