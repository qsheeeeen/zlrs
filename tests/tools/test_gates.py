# SPDX-License-Identifier: Apache-2.0
"""The architecture gate must reject violations and failed scans alike."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

from support import REPO


class GateTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        for name in ("app", "boards", "include", "tools", "tests"):
            shutil.copytree(REPO / name, self.root / name,
                            ignore=shutil.ignore_patterns("build*", "__pycache__"))

    def run_gate(self, **env):
        return subprocess.run(["bash", str(self.root / "tests/gates.sh")],
                              env={**os.environ, **env}, capture_output=True, text=True,
                              timeout=10)

    def test_clean_source_archive_passes_without_git(self):
        result = self.run_gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_optional_documentation_is_checked_when_present(self):
        (self.root / "README.md").write_text("Install the app with signed.uf2\n")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("application-as-UF2 path is forbidden", result.stdout)

    def test_new_firmware_test_directory_needs_a_production_owner(self):
        fixture = self.root / "tests/app/unowned"
        fixture.mkdir()
        (fixture / "testcase.yaml").write_text("tests: {}\n")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("tests/app/unowned/ has no production module", result.stdout)

    def test_failed_search_is_not_a_clean_tree(self):
        binary = self.root / "bin"
        binary.mkdir()
        search = binary / "rg"
        search.write_text("#!/bin/sh\nexit 2\n")
        search.chmod(0o755)
        result = self.run_gate(PATH=str(binary) + os.pathsep + os.environ["PATH"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("scan failed", result.stdout)

        conf = self.root / "app/prj.conf"
        config = re.sub(r"(?m)^CONFIG_LOG_BACKEND_FS_FILES_LIMIT=\d+$",
                        "CONFIG_LOG_BACKEND_FS_FILES_LIMIT=0", conf.read_text())
        conf.write_text(config)
        result = self.run_gate(PATH=str(binary) + os.pathsep + os.environ["PATH"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("scan failed", result.stdout)
        self.assertIn("log ring is 0 bytes", result.stdout)

    def test_missing_boundary_source_fails(self):
        (self.root / "app/src/persist.h").unlink()
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("scan failed", result.stdout)

    def test_application_protocol_can_include_zephyr(self):
        (self.root / "app/src/proto/zephyr_dependency.h").write_text(
            '#include <zephyr/kernel.h>\n')
        result = self.run_gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rf_cannot_modify_private_protocol_progress(self):
        source = self.root / "app/src/rf.c"
        with source.open("a") as output:
            output.write("\nvoid invalid_access(void) { link_data.tx_seq++; }\n")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("private link mechanisms", result.stdout)

    def test_new_production_config_is_checked_before_git_add(self):
        (self.root / "app/production.conf").write_text("CONFIG_ZLRS_APP_DEBUG=y\n")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("a shipped configuration carries a debug option", result.stdout)

    def test_other_services_cannot_control_radio(self):
        source = self.root / "app/src/mgmt.c"
        with source.open("a") as output:
            output.write("\nvoid reset_radio(void) { zlrs_lr2021_abort(); }\n")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("a service other than RF controls the LR2021", result.stdout)
