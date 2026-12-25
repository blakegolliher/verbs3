# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""The test scripts report success only if every check ran and passed.

Stand-ins replace the program, the aws command and docker. Nothing here says
anything about a real store or a real archive.
"""

import functools
import hashlib
import io
import os
import pathlib
import shutil
import signal
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
import urllib.error
import urllib.parse
import urllib.request

import fake_s3

ROOT = pathlib.Path(__file__).resolve().parents[2]

# Copies between files and $STORE/<bucket>/<key>.
FAKE_VERBS3 = """#!/bin/bash
echo "verbs3 $*" >> "$CALLS"
path_of() {
  case $1 in
    s3://*) echo "$STORE/${1#s3://}" ;;
    *) echo "$1" ;;
  esac
}
[[ "$1" == cp ]] || exit 1
to=$(path_of "$3")
mkdir -p "$(dirname "$to")"
if ! cp "$(path_of "$2")" "$to" 2> /dev/null; then
  echo "verbs3: failed"
  exit 1
fi
"""

FAKE_AWS = """#!/bin/bash
echo "aws $*" >> "$CALLS"
# These are --endpoint-url and the URL.
shift 2
case "$1 $2" in
  "s3api get-bucket-versioning")
    [[ "${VERSIONING:-}" != denied ]] || exit 254
    echo "${VERSIONING:-None}"
    ;;
  "s3api list-object-versions")
    [[ -n "${VERSIONS:-}" ]] || exit 254
    echo "$VERSIONS"
    ;;
  "s3api list-objects-v2") find "$STORE/$4/$6" -type f 2> /dev/null | wc -l ;;
  "s3api list-multipart-uploads") echo 0 ;;
  "s3 rm") rm -rf "$STORE/${5#s3://}" ;;
  *) exit 99 ;;
esac
"""


def answer_with(reply, request):
    """Answers every request like this. With a reply, it is a hook."""
    del request  # They all get the same answer.
    return reply


def pack(path, files):
    """Creates an archive with these files, whose data is given by name."""
    with tarfile.open(path, "w:gz") as archive:
        for name, data in files.items():
            entry = tarfile.TarInfo(f"verbs3-0.0.0/{name}")
            entry.size = len(data)
            entry.mode = 0o755
            archive.addfile(entry, io.BytesIO(data))


class ScriptTest(unittest.TestCase):
    """Runs scripts whose commands are stand-ins, and which log their calls.

    Attributes:
        directory: An empty directory, which is deleted at the end.
        bin: Where the stand-ins are. Scripts look for commands here first.
        calls: The file with the log.
        env: The environment variables of the scripts.
        output: What the last script printed.
    """

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = pathlib.Path(directory.name)
        self.bin = self.directory / "bin"
        self.bin.mkdir()
        self.calls = self.directory / "calls"
        self.calls.touch()
        self.env = {
            "PATH": f"{self.bin}:{os.defpath}",
            "HOME": str(self.directory),
            "CALLS": str(self.calls),
        }
        self.output = ""

    def called(self):
        """Returns the calls so far, one on each line."""
        return self.calls.read_text(encoding="utf-8")

    def stub(self, name, text):
        """Installs a stand-in for a command."""
        if not text.startswith("#!"):
            text = f"#!/bin/bash\n{text}\n"
        self.program(self.bin / name, text)

    def program(self, path, text):
        """Creates an executable file.

        Another process writes it. A file that this one has open can get into a
        child that another test starts just then, and nobody can run a program
        while somebody has it open for writing.
        """
        subprocess.run(["install", "-m", "755", "/dev/stdin", path],
                       input=text,
                       text=True,
                       check=True)

    def run_script(self, script, *args):
        """Runs a script of the repository, and returns its exit code."""
        done = subprocess.run(["bash", ROOT / script, *map(str, args)],
                              env=self.env,
                              timeout=60,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT,
                              text=True,
                              check=False)
        self.output = done.stdout
        return done.returncode

    def stop_script(self, started, number, script, *args):
        """Runs a script and stops it.

        Args:
            started: The text among the calls that shows that it is time.
            number: The number of the signal.
            script: The path of the script.
            *args: The arguments of the script.

        Returns:
            Its exit code.
        """
        with subprocess.Popen(["bash", script, *map(str, args)],
                              env=self.env,
                              stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT,
                              text=True) as process:
            try:
                self.assertTrue(
                    fake_s3.wait_until(lambda: started in self.called()))
                process.send_signal(number)
                self.output = process.communicate(timeout=20)[0]
            except subprocess.TimeoutExpired as error:
                self.fail("still runs 20 s after the signal, and said: "
                          f"{error.stdout}")
            finally:
                process.kill()
        return process.returncode

    def assert_failed(self, code, expected_code, reason):
        self.assertEqual(code, expected_code, self.output)
        self.assertRegex(self.output, reason)
        self.assertNotRegex(self.output, "(?m)^(ALL )?PASSED")


class StoreScript(ScriptTest):
    """tests/store.sh."""

    PARENT = "s3://bucket/parent"

    def setUp(self):
        super().setUp()
        self.store = self.directory / "store"
        self.parent = self.store / "bucket/parent"
        self.parent.mkdir(parents=True)
        (self.parent / "sentinel").write_text("someone else's",
                                              encoding="utf-8")
        self.env.update(STORE=str(self.store),
                        AWS_ENDPOINT_URL="http://127.0.0.1:1",
                        AWS_ENDPOINT_URL_S3="http://127.0.0.1:2")
        self.stub("verbs3", FAKE_VERBS3)
        self.stub("aws", FAKE_AWS)
        # Not every machine has these, and none of these groups uses them.
        self.stub("ip", "exit 99")
        self.stub("getent", "exit 99")

    def store_sh(self, *groups, parent=PARENT, scratch=None):
        return self.run_script("tests/store.sh", self.bin / "verbs3", parent,
                               scratch or self.directory, *groups)

    def assert_nothing_was_written(self):
        calls = self.called()
        self.assertNotIn("verbs3 cp", calls)
        self.assertNotIn(" rm ", calls)

    def assert_only_the_sentinel_is_left(self):
        names = [path.name for path in self.parent.iterdir()]
        self.assertEqual(names, ["sentinel"])

    def test_complete_run(self):
        self.assertEqual(self.store_sh("sizes"), 0, self.output)
        self.assertRegex(self.output, "(?m)^PASSED: sizes$")
        self.assertEqual(self.output.count("  ok    "), 29)
        self.assert_only_the_sentinel_is_left()
        prefixes = {
            word.split("/")[4]
            for word in self.called().split()
            if word.startswith(self.PARENT)
        }
        self.assertEqual(len(prefixes), 1, prefixes)
        self.assertRegex(prefixes.pop(), "^run-[0-9]+-[0-9]+-[0-9a-f]{8}$")
        self.assertEqual(list(self.directory.glob("verbs3-store-*")), [])

    def test_bad_arguments(self):
        cases = (
            ([], "usage"),
            (["sycn"], "no group 'sycn'"),
            (["sizes", "Sync"], "no group 'Sync'"),
            ([""], "no group ''"),
            (["sizes sync"], "no group"),
        )
        for groups, reason in cases:
            with self.subTest(groups=groups):
                self.assert_failed(self.store_sh(*groups), 2, reason)
                self.assert_nothing_was_written()
        for parent in ("s3://bucket", "s3://bucket/", "/bucket/parent"):
            with self.subTest(parent=parent):
                self.assert_failed(self.store_sh("sizes", parent=parent), 2,
                                   "not a prefix")
                self.assert_nothing_was_written()
        code = self.store_sh("sizes", scratch=self.directory / "missing")
        self.assert_failed(code, 2, "can't create a directory")
        self.assert_nothing_was_written()

    def test_missing_program_or_endpoint(self):
        (self.bin / "verbs3").chmod(0o644)
        self.assert_failed(self.store_sh("sizes"), 2, "not a program")
        self.stub("verbs3", FAKE_VERBS3)
        del self.env["AWS_ENDPOINT_URL"]
        self.assert_failed(self.store_sh("sizes"), 2, "AWS_ENDPOINT_URL")
        self.assert_nothing_was_written()

    def test_missing_tool(self):
        for tool in ("bash", "dirname", "openssl", "python3", "sha256sum",
                     "cmp", "diff", "find", "split"):
            (self.bin / tool).symlink_to(shutil.which(tool))
        self.env["PATH"] = str(self.bin)
        (self.bin / "aws").unlink()
        self.assert_failed(self.store_sh("sizes"), 2, "'aws' is missing")

    def test_bucket_that_keeps_old_versions(self):
        for status in ("Enabled", "Suspended"):
            with self.subTest(status=status):
                self.env["VERSIONING"] = status
                self.assert_failed(self.store_sh("sizes"), 2,
                                   f"versioning of the bucket is {status}")
                self.assert_nothing_was_written()

    def test_versioning_that_nobody_may_ask_for(self):
        """Tests that the versions themselves show whether something is left."""
        self.env["VERSIONING"] = "denied"
        self.assert_failed(self.store_sh("sizes"), 2, "can't list them either")
        self.assert_nothing_was_written()
        self.env["VERSIONS"] = "0"
        self.assertEqual(self.store_sh("sizes"), 0, self.output)
        self.assertRegex(self.output, "warning: can't find out whether")
        count = 'grep -q "verbs3 cp" "$CALLS" && echo 2 || echo 0'
        self.stub("aws", FAKE_AWS.replace('echo "$VERSIONS"', count))
        self.calls.write_text("", encoding="utf-8")
        self.assert_failed(self.store_sh("sizes"), 1,
                           f"may be left below {self.PARENT}/run-")

    def test_stop_ends_what_runs_in_the_background(self):
        self.stub(
            "verbs3", """
            [[ "$*" != *--compare* ]] || exit 0
            mkdir -p "$STORE/${2#s3://}"
            touch "$STORE/${2#s3://}object"
            trap 'echo stopped >> "$CALLS"; exit 130' INT TERM
            echo started >> "$CALLS"
            sleep 30 &
            wait""")
        code = self.stop_script("started", signal.SIGTERM,
                                ROOT / "tests/store.sh", self.bin / "verbs3",
                                self.PARENT, self.directory, "bench")
        self.assertEqual(code, 130, self.output)
        self.assertRegex(self.output, "(?m)^FAILED: bench$")
        self.assertIn("stopped", self.called())
        self.assert_only_the_sentinel_is_left()

    def test_store_that_cannot_be_listed(self):
        self.stub("aws", "exit 255")
        self.assert_failed(self.store_sh("sizes"), 2, "can't list")
        self.assert_nothing_was_written()

    def test_wrong_data(self):
        self.stub(
            "verbs3", FAKE_VERBS3 +
            'size=$(wc -c < "$to"); head -c "$size" /dev/zero > "$to"\n')
        self.assert_failed(self.store_sh("sizes"), 1, "(?m)^FAILED: sizes$")
        self.assertIn("FAIL  4096 bytes, up RDMA, down TCP", self.output)
        self.assert_only_the_sentinel_is_left()

    def test_crash_is_not_an_expected_failure(self):
        self.stub("verbs3", "echo 'verbs3: no such object'; kill -SEGV $$")
        self.assert_failed(self.store_sh("errors"), 1,
                           "missing object: exit code 139 instead of 1")

    def test_group_without_a_passed_check(self):
        # Nothing that must fail does.
        self.stub("verbs3", "exit 0")
        self.assert_failed(self.store_sh("errors"), 1,
                           "no check passed in the group errors")

    def test_bad_fixture_size(self):
        self.stub("openssl", "echo short")
        self.assert_failed(self.store_sh("sizes"), 2,
                           "could not create a test file")
        self.assertRegex(self.output, "(?m)^FAILED: sizes$")

    def test_failed_cleanup(self):
        remove = 'rm -rf "$STORE/${5#s3://}"'
        cases = (
            (remove, "exit 1"),
            (remove, "true"),
            ("echo 0", "echo 1"),
        )
        for old, new in cases:
            with self.subTest(old=old, new=new):
                self.assertIn(old, FAKE_AWS)
                self.stub("aws", FAKE_AWS.replace(old, new))
                self.assert_failed(self.store_sh("sizes"), 1,
                                   f"may be left below {self.PARENT}/run-")
                self.assertNotIn("FAIL  4096", self.output)


# Runs the script for the container on this machine, with other paths.
FAKE_DOCKER = """#!/bin/bash
[[ "$1 $2 $3 $6 $7" == "run --rm -v bash -c" ]] || exit 99
files=${4%:/v:ro}
export IMAGE=$5
script=$8
export WORK=$files/work-${IMAGE//[:\\/]/-}
mkdir "$WORK"
# This is the first one, because both directories can be below /tmp.
script=${script//\\/tmp\\//$WORK/}
script=${script//\\/v\\//$files/}
script=${script//\\/etc\\/dnf\\//$WORK/}
exec bash -c "$script" "${@:9}"
"""

VERBS3_IN_CONTAINER = """#!/bin/bash
if [[ "$1" == --version ]]; then
  echo "verbs3 0.0.0"
  exit 0
fi
if [[ -e "$WORK/installed" ]]; then
  echo "verbs3: lo with the address 127.0.0.1 is not an RDMA NIC with a RoCE" \\
    "v2 address"
else
  echo "verbs3: the RDMA libraries are not installed (...)."
fi
exit 1
"""


class VerifyScript(ScriptTest):
    """packaging/verify.sh, with an archive that isn't a real one."""

    IMAGES = 4

    def setUp(self):
        super().setUp()
        self.env["DOCKER"] = str(self.bin / "docker")
        self.stub("docker", FAKE_DOCKER)
        self.stub("dnf", 'touch "$WORK/installed"')
        self.stub("apt-get", '[[ "$1" == update ]] || touch "$WORK/installed"')
        self.stub("ldconfig", "echo libibverbs.so.1; echo libmlx5.so.1")
        self.stub("strings", "echo hello")
        self.set_needs()

    def set_needs(self, needed="libc.so.6", glibc="GLIBC_2.28"):
        """Sets what readelf says about the program."""
        self.stub(
            "readelf", f"""
            case $1 in
              -d) printf ' (NEEDED) Shared library: [%s]\\n' {needed} ;;
              --version-info) echo "Name: {glibc} Flags: none" ;;
            esac""")

    def archive(self, binary=VERBS3_IN_CONTAINER, leave_out=None):
        """Creates an archive and its checksum, and returns its path."""
        files = {
            "verbs3": binary.encode(),
            "README.md": b"text",
            "LICENSE": b"text",
            "THIRD_PARTY_NOTICES": b"text",
        }
        files.pop(leave_out, None)
        path = self.directory / "verbs3-0.0.0.tar.gz"
        pack(path, files)
        self.write_checksum(path.read_bytes())
        return path

    def write_checksum(self, data, name="verbs3-0.0.0.tar.gz"):
        line = f"{hashlib.sha256(data).hexdigest()}  {name}\n"
        (self.directory / "SHA256SUMS").write_text(line, encoding="utf-8")

    def verify_sh(self, *args):
        """Runs the script, with a good archive if there are no arguments."""
        return self.run_script("packaging/verify.sh",
                               *(args or (self.archive(),)))

    def test_complete_run(self):
        self.assertEqual(self.verify_sh(), 0, self.output)
        self.assertRegex(self.output, "(?m)^ALL PASSED$")
        self.assertEqual(self.output.count(": starts, says what to install"),
                         self.IMAGES)

    def test_bad_arguments_and_missing_tools(self):
        self.assert_failed(self.verify_sh("a", "b"), 2, "usage")
        self.assert_failed(self.verify_sh(self.directory / "missing.tar.gz"), 2,
                           "no such file")
        broken = self.directory / "broken.tar.gz"
        broken.write_bytes(b"no archive")
        self.write_checksum(b"no archive", broken.name)
        self.assert_failed(self.verify_sh(broken), 2, "can't unpack")
        self.env["DOCKER"] = "no-such-docker"
        self.assert_failed(self.verify_sh(), 2, "'no-such-docker' is missing")

    def test_damaged_archive(self):
        """Changes one byte, which is enough wherever it is."""
        path = self.archive()
        good = path.read_bytes()
        for position in (0, 9, len(good) // 2, len(good) - 1):
            with self.subTest(position=position):
                damaged = bytearray(good)
                damaged[position] ^= 1
                path.write_bytes(damaged)
                self.assert_failed(self.verify_sh(path), 2,
                                   "doesn't match SHA256SUMS")
        path.write_bytes(good)
        self.assertEqual(self.verify_sh(path), 0, self.output)

    def test_checksum_of_nothing_or_of_something_else(self):
        path = self.archive()
        self.write_checksum(path.read_bytes(), "verbs3-0.0.1.tar.gz")
        self.assert_failed(self.verify_sh(path), 2, "doesn't match SHA256SUMS")
        (self.directory / "SHA256SUMS").write_text("", encoding="utf-8")
        self.assert_failed(self.verify_sh(path), 2, "doesn't match SHA256SUMS")
        (self.directory / "SHA256SUMS").unlink()
        self.assert_failed(self.verify_sh(path), 2, "doesn't match SHA256SUMS")

    def test_archive_without_a_file(self):
        self.assert_failed(self.verify_sh(self.archive(leave_out="LICENSE")), 1,
                           "FAIL  contains LICENSE")

    def test_binary_with_unwanted_dependencies(self):
        cases = (
            ("needed", "libc.so.6 libcurl.so.4", "needs nothing but glibc"),
            ("needed", "", "needs nothing but glibc"),
            ("glibc", "GLIBC_2.34", "runs with glibc 2.28"),
            ("glibc", "", "runs with glibc 2.28"),
        )
        for name, value, reason in cases:
            with self.subTest(name=name, value=value):
                self.set_needs(**{name: value})
                self.assert_failed(self.verify_sh(), 1, f"FAIL  {reason}")
        self.set_needs()
        self.stub("strings", "echo libcufile.so")
        self.assert_failed(self.verify_sh(), 1, "FAIL  no trace of cuObject")

    def test_every_container_fails(self):
        self.stub("docker",
                  "echo 'verbs3 0.0.0'; echo '== every check passed'; exit 42")
        self.assert_failed(self.verify_sh(), 1, "exit code 42")
        self.assertEqual(self.output.count("FAIL  "), self.IMAGES)

    def test_one_container_fails(self):
        cases = (
            ("exit code 125", "echo 'no such image'; exit 125"),
            # This one stops too early.
            ("exit code 0", "echo 'verbs3 0.0.0'; exit 0"),
        )
        for reason, body in cases:
            with self.subTest(body=body):
                failure = f'[[ "$5" != ubuntu:22.04 ]] || {{ {body}; }}\n'
                self.stub("docker",
                          FAKE_DOCKER.replace("files=", failure + "files=", 1))
                self.assert_failed(self.verify_sh(), 1, reason)
                self.assertEqual(self.output.count("FAIL  "), 1, self.output)
                self.assertIn("FAIL  ubuntu:22.04", self.output)

    def test_packages_cannot_be_installed(self):
        self.stub("dnf", "echo 'no mirror'; exit 1")
        self.assert_failed(self.verify_sh(), 1,
                           "no mirror\n.*could not install the RDMA packages")
        self.assertEqual(self.output.count("FAIL  rockylinux"), 2)

    def test_installed_packages_lack_a_library(self):
        self.stub("ldconfig", "echo libibverbs.so.1")
        self.assert_failed(self.verify_sh(), 1, "libmlx5.so.1 is missing")

    def test_program_crashes(self):
        crash = VERBS3_IN_CONTAINER.replace("exit 1", "kill -SEGV $$")
        self.assert_failed(self.verify_sh(self.archive(crash)), 1,
                           "ended with 139 instead of 1")

    def test_program_fails_for_another_reason(self):
        other = VERBS3_IN_CONTAINER.replace("is not an RDMA NIC", "is wrong")
        self.assert_failed(self.verify_sh(self.archive(other)), 1,
                           "did not say: is not an RDMA NIC")


# Runs commands on this machine. "/v/" are the files of the archive.
FAKE_DOCKER_WITH_NIC = """#!/bin/bash
echo "docker $*" >> "$CALLS"
if [[ "$1" == build ]]; then
  cat > /dev/null
  exit 0
fi
while [[ "$1" != verbs3-nic-test ]]; do
  [[ "$1" != *:/v:ro ]] || files=${1%:/v:ro}
  shift
done
shift
exec "${@/#\\/v\\//$files/}"
"""

# Gets the program, a prefix, a scratch directory and a group.
FAKE_STORE_SH = """#!/bin/bash
echo "store.sh $*" >> "$CALLS"
group=$4
stop() {
  trap '' INT TERM
  sleep 0.2
  echo "deleted $group" >> "$CALLS"
  echo "FAILED: $group"
  exit 130
}
if [[ "$group" == "${MISSES:-}" ]]; then
  trap 'missed=1' TERM
  echo "starting" >> "$CALLS"
  until [[ -n "${missed:-}" ]]; do sleep 0.1; done
fi
trap stop INT TERM
if [[ "$group" == "${HANGS:-}" ]]; then
  echo "hangs" >> "$CALLS"
  sleep 30 &
  wait
fi
[[ -z "${WARNS:-}" ]] || echo "warning: something about $group"
if [[ "$group" == "${FAILS:-}" ]]; then
  echo "  FAIL  reason"
  echo "FAILED: $group"
  exit 1
fi
echo "PASSED: $group"
"""


class NicScript(ScriptTest):
    """packaging/test_on_nic.sh, with a stand-in for tests/store.sh."""

    GROUPS = ("sizes", "sync", "interrupt", "errors", "retries", "notoken",
              "tls", "bench")

    def setUp(self):
        super().setUp()
        tree = self.directory / "tree"
        (tree / "packaging").mkdir(parents=True)
        (tree / "tests").mkdir()
        self.script = tree / "packaging/test_on_nic.sh"
        shutil.copy(ROOT / "packaging/test_on_nic.sh", self.script)
        self.program(tree / "tests/store.sh", FAKE_STORE_SH)
        self.stub("docker", FAKE_DOCKER_WITH_NIC)
        self.stub("find", "exit 0")
        self.archive = self.directory / "verbs3-0.0.0.tar.gz"
        self.pack('echo "verbs3 $1"')

    def pack(self, program):
        """Creates an archive whose program is this shell script."""
        pack(self.archive, {"verbs3": f"#!/bin/bash\n{program}\n".encode()})

    def assert_failed(self, code, expected_code, reason):
        """Checks a failure, although single groups can have passed."""
        self.assertEqual(code, expected_code, self.output)
        self.assertRegex(self.output, reason)
        self.assertNotIn("ALL PASSED", self.output)

    def run_on_nic(self, *args):
        return self.run_script(self.script,
                               *(args or (self.archive, "s3://bucket/x/")))

    def test_complete_run(self):
        self.assertEqual(self.run_on_nic(), 0, self.output)
        self.assertRegex(self.output, "(?m)^ALL PASSED$")
        started = [
            line.split()
            for line in self.called().splitlines()
            if line.startswith("store.sh")
        ]
        self.assertCountEqual(
            [(words[2], words[4]) for words in started],
            [(f"s3://bucket/x/{group}", group) for group in self.GROUPS])

    def test_every_part_counts(self):
        self.pack('[[ "$1" != check ]]')
        self.assert_failed(self.run_on_nic(), 1, "(?m)^FAILED$")
        self.pack('[[ "$1" != bench ]]')
        self.assert_failed(self.run_on_nic(), 1, "(?m)^FAILED$")
        self.pack("exit 0")
        self.env["FAILS"] = "tls"
        self.assert_failed(self.run_on_nic(), 1,
                           "FAIL  reason\nFAILED: tls\n(.*\n)*FAILED$")

    def test_libraries_of_nvidia(self):
        self.stub("find", "echo /usr/lib/libcufile.so")
        self.assert_failed(self.run_on_nic(), 1, "/usr/lib/libcufile.so")
        # This says nothing about whether there are any.
        self.stub("find", "echo 'cannot search' >&2; exit 1")
        self.assert_failed(self.run_on_nic(), 1, "cannot search")

    def test_warnings_are_shown_after_a_success(self):
        self.env["WARNS"] = "1"
        self.assertEqual(self.run_on_nic(), 0, self.output)
        self.assertIn("warning: something about tls", self.output)

    def test_group_that_misses_the_first_signal(self):
        """Tests a group that is only just starting when the signal comes.

        It must not run to its end.
        """
        self.env.update(HANGS="sync", MISSES="sync")
        code = self.stop_script("starting", signal.SIGTERM, self.script,
                                self.archive, "s3://bucket/x/")
        self.assert_failed(code, 130, "FAILED: sync\n(.*\n)*FAILED$")
        self.assertIn("deleted sync", self.called())

    def test_stop_waits_until_all_objects_are_deleted(self):
        for number in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=number):
                self.calls.write_text("", encoding="utf-8")
                self.env["HANGS"] = "sync"
                code = self.stop_script("hangs", number, self.script,
                                        self.archive, "s3://bucket/x/")
                self.assert_failed(code, 130, "FAILED: sync\n(.*\n)*FAILED$")
                self.assertIn("deleted sync", self.called())


class SetupScript(ScriptTest):
    """scripts/setup.sh, on a system with dnf."""

    def setUp(self):
        super().setUp()
        self.stub("id", "echo 0")
        # The last argument is the name of the package.
        self.stub("rpm", '[[ " ${LACKS:-} " != *" ${*: -1} "* ]]')
        self.stub(
            "dnf", """
            echo "dnf $*" >> "$CALLS"
            [[ "$*" != *" ${UNKNOWN:-no such package}"* ]]""")
        self.stub(
            "python3", """
            [[ "$1 $2" == "-c import botocore" && -z "${NO_BOTOCORE:-}" ]]""")

    def test_everything_is_there(self):
        self.assertEqual(self.run_script("scripts/setup.sh"), 0, self.output)
        self.assertIn("All packages are installed.", self.output)

    def test_missing_packages_are_listed(self):
        cases = (
            ("LACKS", "cmake", "cmake"),
            ("LACKS", "python3", "python3"),
            ("NO_BOTOCORE", "1", "python3-botocore"),
        )
        for name, value, package in cases:
            with self.subTest(package=package):
                self.env[name] = value
                self.assertEqual(self.run_script("scripts/setup.sh"), 1,
                                 self.output)
                self.assertRegex(self.output, f"(?m)^MISSING  {package}\\b")
                self.assertRegex(self.output, f"dnf install -y {package}\n")
                self.assertNotIn("All packages", self.output)
                self.assertEqual(self.called(), "")
                del self.env[name]

    def test_install(self):
        self.env.update(LACKS="cmake make", NO_BOTOCORE="1")
        self.assertEqual(self.run_script("scripts/setup.sh", "--install"), 0,
                         self.output)
        self.assertEqual(
            self.called(),
            "dnf install -y cmake make\ndnf install -y python3-botocore\n")

    def test_failed_install(self):
        self.env.update(LACKS="cmake",
                        NO_BOTOCORE="1",
                        UNKNOWN="python3-botocore")
        self.assertEqual(self.run_script("scripts/setup.sh", "--install"), 1,
                         self.output)
        # The other packages are installed nevertheless.
        self.assertIn("dnf install -y cmake\n", self.called())
        self.assertIn("Only the tests need python3-botocore", self.output)

    def test_bad_arguments_and_other_systems(self):
        for args in (("--instal",), ("--install", "now")):
            with self.subTest(args=args):
                self.assertEqual(self.run_script("scripts/setup.sh", *args), 2,
                                 self.output)
                self.assertIn("usage", self.output)
        self.stub("uname", "echo Darwin")
        self.assertEqual(self.run_script("scripts/setup.sh", "--install"), 2,
                         self.output)
        self.assertIn("Linux only", self.output)
        self.assertEqual(self.called(), "")


class DeveloperScripts(ScriptTest):
    """The other scripts, as far as they get without their programs."""

    def test_bad_arguments(self):
        cases = (
            ("packaging/build.sh", "now"),
            ("scripts/format.sh", "--chekc"),
            ("scripts/format.sh", "--check", "src"),
            ("scripts/lint.sh", "build", "src"),
        )
        for script, *args in cases:
            with self.subTest(script=script, args=args):
                self.assertEqual(self.run_script(script, *args), 2, self.output)
                self.assertIn(f"usage: {script}", self.output)

    def test_format_needs_the_right_versions(self):
        """Tests that no file is touched with another version."""
        versions = {
            "clang-format": "clang-format version 22.1.8",
            "yapf": "yapf 0.43.0",
            "shfmt": "v3.15.0",
        }
        report = """
            [[ "$*" == --version ]] || { echo "formats" >> "$CALLS"; exit; }
            echo """
        for wrong, needed in versions.items():
            with self.subTest(program=wrong):
                for program, version in versions.items():
                    self.stub(program, report + f"'{version}'")
                self.stub(wrong, report + "'0.0.1'")
                self.assertEqual(self.run_script("scripts/format.sh"), 2,
                                 self.output)
                self.assertIn(f"this needs {needed}", self.output)
                self.assertEqual(self.called(), "")

    def test_lint_needs_a_build_directory(self):
        code = self.run_script("scripts/lint.sh", self.directory)
        self.assertEqual(code, 2, self.output)
        self.assertIn("run cmake first", self.output)


class Helpers(ScriptTest):
    """The servers that tests/store.sh starts."""

    def setUp(self):
        super().setUp()
        # What the server under test prints.
        self.log = self.directory / "log"
        self.store = fake_s3.FakeS3()
        threading.Thread(target=self.store.serve_forever,
                         args=(0.02,),
                         daemon=True).start()
        self.addCleanup(self.store.server_close)
        self.addCleanup(self.store.shutdown)

    def logged(self):
        """Returns what the server has printed so far."""
        return self.log.read_text(encoding="utf-8")

    def start(self, script, *args):
        """Starts a server, and returns its process and the URL of an object."""
        with self.log.open("w", encoding="utf-8") as log:
            process = subprocess.Popen(
                [sys.executable, ROOT / "tests" / script, *args],
                stdout=log,
                stderr=subprocess.STDOUT)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        self.assertTrue(
            fake_s3.wait_until(lambda: "listening on" in self.logged()))
        port = self.logged().split()[2]
        return process, f"http://127.0.0.1:{port}/bucket/key"

    def assert_ends_cleanly(self, process):
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(5), 0, self.logged())
        self.assertNotIn("Traceback", self.logged())

    def test_proxy_forwards(self):
        self.store.put("key", b"data")
        process, url = self.start("flaky_proxy.py", self.store.endpoint,
                                  "127.0.0.1")
        with urllib.request.urlopen(url, timeout=5) as reply:
            self.assertEqual(reply.read(), b"data")
        self.assert_ends_cleanly(process)

    def test_proxy_closes_when_a_reply_ends_too_early(self):
        for headers in ({}, {"Transfer-Encoding": "chunked"}):
            with self.subTest(headers=headers):
                reply = fake_s3.Reply(body=b"4\r\ndata",
                                      headers=headers,
                                      length=None if headers else 100)
                self.store.hook = functools.partial(answer_with, reply)
                process, url = self.start("flaky_proxy.py", self.store.endpoint,
                                          "127.0.0.1")
                errors = (urllib.error.URLError, ConnectionError)
                with self.assertRaises(errors):
                    urllib.request.urlopen(url, timeout=5)
                self.assertTrue(
                    fake_s3.wait_until(
                        lambda: "middle of a message" in self.logged()))
                self.assert_ends_cleanly(process)

    def test_server_that_ignores_tokens(self):
        process, url = self.start("ignores_token.py", "127.0.0.1")
        upload = urllib.request.Request(url,
                                        method="PUT",
                                        headers={"x-amz-rdma-token": "token"},
                                        data=b"")
        with urllib.request.urlopen(upload, timeout=5) as reply:
            self.assertEqual(reply.status, 200)
            self.assertTrue(reply.headers["ETag"])
        self.assertIn("PUT /bucket/key with a token, 0 bytes\n", self.logged())
        self.assert_ends_cleanly(process)

    def test_server_that_ignores_tokens_reports_its_defects(self):
        process, url = self.start("ignores_token.py", "127.0.0.1")
        address = ("127.0.0.1", urllib.parse.urlsplit(url).port)
        with socket.create_connection(address, timeout=5) as client:
            client.sendall(
                b"PUT /bucket/key HTTP/1.1\r\nContent-Length: many\r\n\r\n")
            self.assertEqual(client.recv(100), b"")
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(5), 1)
        self.assertIn("ValueError", self.logged())


if __name__ == "__main__":
    unittest.main()
