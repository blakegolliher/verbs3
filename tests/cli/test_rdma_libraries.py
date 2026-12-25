# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""What happens if the RDMA libraries are missing or too old.

Then RDMA ends with a clear message, before anything is sent. TCP doesn't need
them. tests/rdma_test.cc is about libraries that are complete.
"""

import subprocess
import unittest

import cli_test

# Every function that verbs3 needs, by library.
FUNCTIONS = {
    "libibverbs.so.1": [
        "ibv_get_device_list", "ibv_free_device_list", "ibv_get_device_name",
        "ibv_open_device", "ibv_close_device", "ibv_query_port",
        "ibv_query_gid", "ibv_alloc_pd", "ibv_dealloc_pd", "ibv_create_cq",
        "ibv_destroy_cq", "ibv_create_srq", "ibv_destroy_srq", "ibv_modify_qp",
        "ibv_destroy_qp", "ibv_reg_mr", "ibv_dereg_mr"
    ],
    "libmlx5.so.1": ["mlx5dv_is_supported", "mlx5dv_create_qp"],
}
NOT_INSTALLED = (r"the RDMA libraries are not installed \(.*{}.*\)\.\n"
                 r".*dnf install")
# How far a healthy library gets, because this address belongs to no NIC.
NO_NIC = "is not an RDMA NIC with a RoCE v2 address"


class RdmaLibrariesTest(cli_test.CliTest):
    """Runs commands with libraries of its own."""

    def setUp(self):
        super().setUp()
        self.libraries = self.directory / "libraries"
        self.libraries.mkdir()
        self.install()

    def environment(self):
        # The loader looks here first.
        return {**super().environment(), "LD_LIBRARY_PATH": str(self.libraries)}

    def install(self, without=None):
        """Builds libraries whose functions do nothing.

        They have all functions but the one in `without`.
        """
        compiler = ["cc", "-shared", "-fPIC", "-x", "c", "-"]
        for library, functions in FUNCTIONS.items():
            code = "".join(
                f"void {function}(void) {{}}\n" for function in functions
                if function != without)
            command = [*compiler, "-o", self.libraries / library]
            subprocess.run(command, input=code, text=True, check=True)

    def damage(self, library):
        """Makes the loader fail as if there were no such library."""
        (self.libraries / library).write_text("not a library", encoding="utf-8")

    def check(self):
        return self.verbs3("check", "s3://bucket/x/", "--nics", "127.0.0.1")

    def assert_refused(self, result, reason):
        self.assert_failed(result, reason)
        self.assertEqual(self.store.requests, [])

    def test_complete_libraries(self):
        self.assert_refused(self.check(), NO_NIC)

    def test_missing_library(self):
        for library in FUNCTIONS:
            with self.subTest(library):
                self.damage(library)
                self.assert_refused(self.check(), NOT_INSTALLED.format(library))
                self.install()

    def test_missing_function(self):
        """Leaves out each one, also those that are only needed at the end."""
        for library, functions in FUNCTIONS.items():
            for function in functions:
                with self.subTest(function):
                    self.install(without=function)
                    self.assert_refused(
                        self.check(),
                        f"{library} is too old: it has no {function}\n")

    def test_every_rdma_command(self):
        self.damage("libibverbs.so.1")
        path = self.directory / "file"
        path.write_bytes(b"data")
        commands = (
            ("cp", path, "s3://bucket/key"),
            ("cp", "s3://bucket/key", self.directory / "copy"),
            ("sync", self.directory, "s3://bucket/x/"),
            ("bench", "s3://bucket/x/"),
            ("bench", "s3://bucket/x/", "--compare"),
        )
        for command in commands:
            with self.subTest(command=command):
                self.assert_refused(self.verbs3(*command),
                                    NOT_INSTALLED.format("libibverbs"))

    def test_tcp_needs_none_of_them(self):
        for library in FUNCTIONS:
            self.damage(library)
        path = self.directory / "file"
        path.write_bytes(b"data")
        copy = self.directory / "copy"
        self.assert_succeeded(self.tcp("cp", path, "s3://bucket/key"))
        self.assert_succeeded(self.tcp("cp", "s3://bucket/key", copy))
        self.assertEqual(copy.read_bytes(), b"data")
        self.assert_failed(
            self.tcp("cp", path, "s3://bucket/key", "--nics", "127.0.0.1"),
            NO_NIC)


if __name__ == "__main__":
    unittest.main()
