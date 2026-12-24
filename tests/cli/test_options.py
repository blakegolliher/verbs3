# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""A wrong command line ends the program before it sends anything. W18

tests/options_test.cpp has all the cases.
"""

import re
import unittest
from pathlib import Path

from cli_test import CliTest

README = Path(__file__).resolve().parents[2] / "README.md"


class OptionsTest(CliTest):

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.file.write_bytes(b"data")

    def test_nothing_is_sent_after_a_mistake(self):
        cp = ("cp", self.file, "s3://bucket/a")
        for arguments, reason in (((*cp, "--part-size=5242880q"), "unit"),
                                  ((*cp, "--skip-unchanged=false"), "--skip-unchanged takes no value"),
                                  ((*cp, "--skip-unchanged"), "--skip-unchanged is not an option of cp"),
                                  ((*cp, "--threads"), "--threads needs a value"),
                                  (("bench", "s3://bucket/", "--compare", "--transport", "tcp"), "--compare"),
                                  ((*cp, "more"), "usage: verbs3 cp")):
            with self.subTest(arguments[3:]):
                self.assert_failed(self.verbs3(*arguments), reason)
        self.assertEqual(self.store.requests, [])

    def test_help_and_mistaken_commands(self):
        help_text = self.verbs3("--help")
        self.assert_succeeded(help_text)
        self.assertEqual(self.verbs3("cp", "-h").out, help_text.out)
        nothing = self.verbs3()
        self.assertEqual((nothing.code, nothing.err), (2, help_text.out))
        unknown = self.verbs3("copy", "a", "b")
        self.assertEqual(unknown.code, 2)
        self.assertIn("unknown command 'copy'", unknown.err)

    def test_readme_has_the_same_options_as_the_help(self):
        of_help = set(re.findall(r"(?m)^  (?:-[vh], )?(-[a-z-]+)", self.verbs3("--help").out))
        table = README.read_text().split("| Option | Meaning |")[1].split("\n\n")[0]
        names = [line.split(" | ")[0] for line in table.splitlines() if line.startswith("| `")]
        of_readme = {re.findall(r"`(-[a-z-]+)", cell)[-1] for cell in names}
        self.assertGreater(len(of_help), 10)
        self.assertEqual(of_help, of_readme)


if __name__ == "__main__":
    unittest.main()
