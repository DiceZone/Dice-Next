"""Keep selective packaging builds from dropping required executables."""
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest


class ReleaseTargetsTests(unittest.TestCase):
    def select_version(self, tags, channel, explicit=""):
        selector = pathlib.Path(__file__).with_name("select-release-version.py")
        return subprocess.run(
            [sys.executable, str(selector), "--channel", channel, "--run", "123", "--version", explicit],
            input="\n".join(tags), text=True, capture_output=True,
        )

    def test_transition_and_decimal_carry(self):
        cases = (
            (["v3.0.0-beta.998"], "beta", "", "v3.0.0-beta.999"),
            (["v3.0.0-beta.999"], "stable", "", "v3.0.1"),
            (["v3.0.1"], "pre", "", "v3.0.2-pre(123)"),
            (["v3.0.1", "v3.0.2-pre(123)"], "beta", "", "v3.0.3-beta(123)"),
            (["v3.0.9"], "stable", "", "v3.1.0"),
            (["v3.1.0"], "stable", "", "v3.1.1"),
            (["v3.9.9-beta(120)"], "stable", "", "v3.10.0"),
            (["v3.10.0"], "stable", "4.0.0", "v4.0.0"),
        )
        for tags, channel, explicit, expected in cases:
            with self.subTest(expected=expected):
                run = self.select_version(tags, channel, explicit)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertIn(f"tag={expected}", run.stdout.splitlines())
        for channel in ("beta", "pre"):
            self.assertNotEqual(self.select_version(["v3.0.0-beta.999"], channel).returncode, 0)

    def test_stable_build_keeps_plain_tag_and_asset_names(self):
        for value, build in (("3.0.9(1)", "1"), ("v3.0.9(65535)", "65535"), ("3.0.9", "0"), ("", "0")):
            with self.subTest(value=value):
                run = self.select_version(["v3.0.8"], "stable", value)
                self.assertEqual(run.returncode, 0, run.stderr)
                release = dict(line.split("=", 1) for line in run.stdout.splitlines())
                self.assertEqual(release["version"], "3.0.9")
                self.assertEqual(release["tag"], "v3.0.9")
                self.assertEqual(release["build"], build)
                self.assertEqual(release["manifest_prerelease"], "false")
                self.assertEqual(release["flutter_apk"], "DiceNext-App-3.0.9-arm64.apk")

    def test_stable_build_reaches_binaries_and_manifest(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        for job in ("linux", "windows", "macos", "android"):
            job_body = re.split(r"\n  [\w-]+:\n", workflow.split(f"\n  {job}:\n", 1)[1], maxsplit=1)[0]
            self.assertIn("DICENEXT_RELEASE_BUILD: ${{ needs.version.outputs.build }}", job_body)
        publish = workflow.split("\n  release:\n", 1)[1]
        self.assertIn("RELEASE_BUILD: ${{ needs.version.outputs.build }}", publish)
        self.assertIn('--argjson build "$RELEASE_BUILD"', publish)

        run = self.select_version(["v3.0.8"], "stable", "3.0.9(1)")
        self.assertEqual(run.returncode, 0, run.stderr)
        release = dict(line.split("=", 1) for line in run.stdout.splitlines())
        with tempfile.TemporaryDirectory() as temp:
            source = pathlib.Path(temp) / "version_build.cpp"
            header = source.with_suffix(".h")
            subprocess.run([
                "cmake", "-DMODE=PREPARE", f"-DVERSION={release['version']}",
                f"-DCHANNEL={release['channel']}", f"-DFIXED_BUILD={release['build']}",
                f"-DOUT={source}", f"-DOUTHDR={header}", "-P", str(root / "server/cmake/bump_build.cmake"),
            ], check=True, cwd=temp)
            self.assertIn("int buildNumber() { return 1; }", source.read_text(encoding="utf-8"))
            self.assertIn('#define DICE_VER_STRING "3.0.9.1"', header.read_text(encoding="utf-8"))

    def test_explicit_build_cannot_overwrite_a_tag_or_change_prerelease_numbering(self):
        for channel, value in (("stable", "3.0.8(1)"), ("stable", "3.0.9(65536)"),
                               ("stable", "3.0.9(-1)"), ("beta", "3.0.9(1)"), ("pre", "3.0.9(1)")):
            with self.subTest(channel=channel, value=value):
                self.assertNotEqual(self.select_version(["v3.0.8"], channel, value).returncode, 0)

    def test_windows_zip_regression_runs_before_packaging(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        windows = workflow.split("  windows:", 1)[1].split("  macos:", 1)[0]
        self.assertLess(windows.index("run: ./tools/test-release-zip.ps1"),
                        windows.index("- name: Package"))

    def test_every_platform_checks_the_actual_package_before_upload(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        for job, following in (("linux", "windows"), ("windows", "macos"),
                               ("macos", "android-signing")):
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
        self.assertIn("path: main/release/DiceNext-android-${{ matrix.arch }}.apk", android)
        release = workflow.split("  release:", 1)[1]
        self.assertIn("uses: actions/download-artifact@v8", release)
        self.assertIn("artifacts/DiceNext-android-arm64/*.apk", release)
        self.assertIn("artifacts/DiceNext-android-amd64/*.apk", release)
        self.assertIn("artifacts/DiceNext-android-armv7/*.apk", release)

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
            artifacts = workspace / "artifacts"
            artifacts.mkdir()
            (artifacts / "DiceNext-android-arm64.apk").write_bytes(b"signed-apk")
            (artifacts / "DiceNext-android-amd64.apk").mkdir()
            (artifacts / "DiceNext-android-amd64.apk" / "DiceNext-android-amd64.apk").write_bytes(b"x64-apk")
            (artifacts / "DiceNext-android-armv7.apk").write_bytes(b"armv7-apk")
            for platform in ("linux-amd64", "linux-arm64", "macos-arm64", "macos-amd64", "windows-amd64", "windows-arm64"):
                directory = artifacts / f"DiceNext-{platform}"
                directory.mkdir()
                (directory / ("app.zip" if platform.startswith("windows") else "app.tar.gz")).touch()
            run = self.select_version(["v3.0.0-beta.992"], "beta")
            self.assertEqual(run.returncode, 0, run.stderr)
            outputs = dict(line.split("=", 1) for line in run.stdout.splitlines())
            self.assertEqual(outputs["tag"], "v3.0.0-beta.993")
            self.assertEqual(outputs["webview_apk"], "DiceNext-beta-3.0.0-993-arm64-webview.apk")
            self.assertEqual(outputs["flutter_apk"], "DiceNext-App-beta-3.0.0-993-arm64.apk")
            self.assertEqual(outputs["webview_apk_x86_64"], "DiceNext-beta-3.0.0-993-x86_64-webview.apk")
            self.assertEqual(outputs["webview_apk_armv7"], "DiceNext-beta-3.0.0-993-armv7-webview.apk")
            self.assertEqual(outputs["flutter_apk_armv7"], "DiceNext-App-beta-3.0.0-993-armv7.apk")
            verify = shell_step("Verify release assets").replace("${{ needs.android.result }}", "success")
            subprocess.run([bash, "-c", verify], cwd=temp, check=True, env={
                **os.environ, "APK_NAME": outputs["webview_apk"],
                "APK_NAME_X86_64": outputs["webview_apk_x86_64"],
                "APK_NAME_ARMV7": outputs["webview_apk_armv7"]})
            published = sorted(p for p in artifacts.rglob("*.apk") if p.is_file())
            self.assertEqual([(p.parent.name, p.name, p.read_bytes()) for p in published], [
                ("DiceNext-android-amd64", outputs["webview_apk_x86_64"], b"x64-apk"),
                ("DiceNext-android-arm64", outputs["webview_apk"], b"signed-apk"),
                ("DiceNext-android-armv7", outputs["webview_apk_armv7"], b"armv7-apk"),
            ])

    def test_macos_builds_manager_core_and_mcp_probe(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        macos = workflow.split("  macos:", 1)[1].split("  release:", 1)[0]
        command = re.search(r"cmake --build server/build --target (.*?) --parallel", macos)
        self.assertIsNotNone(command)
        self.assertTrue({"dice-next-server", "dice-next-launcher", "dice-next-mcp-probe"}
                        <= set(command.group(1).split()))


if __name__ == "__main__":
    unittest.main()
