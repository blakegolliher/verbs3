# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
"""A wrong command line ends the program before it sends anything.

tests/options_test.cc has all the cases.
"""

import pathlib
import re
import unittest

import cli_test

README = pathlib.Path(__file__).resolve().parents[2] / "README.md"


class OptionsTest(cli_test.CliTest):
    """The command line, and what the user reads about it."""

    def setUp(self):
        super().setUp()
        self.file = self.directory / "file"
        self.file.write_bytes(b"data")

    def test_nothing_is_sent_after_a_mistake(self):
        copy = ("cp", self.file, "s3://bucket/a")
        compare = ("bench", "s3://bucket/", "--compare")
        cases = (
            ((*copy, "--part-size=5242880q"), "unit"),
            ((*copy, "--skip-unchanged=false"),
             "--skip-unchanged takes no value"),
            ((*copy, "--skip-unchanged"),
             "--skip-unchanged is not an option of cp"),
            ((*copy, "--threads"), "--threads needs a value"),
            ((*compare, "--transport", "tcp"), "--compare"),
            ((*copy, "more"), "usage: verbs3 cp"),
        )
        for arguments, reason in cases:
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
        help_text = self.verbs3("--help").out
        of_help = set(re.findall(r"(?m)^  (?:-[vh], )?(-[a-z-]+)", help_text))
        _, _, rest = README.read_text(
            encoding="utf-8").partition("| Option | Meaning |")
        table, _, _ = rest.partition("\n\n")
        names = [
            line.split(" | ")[0]
            for line in table.splitlines()
            if line.startswith("| `")
        ]
        of_readme = {re.findall(r"`(-[a-z-]+)", name)[-1] for name in names}
        self.assertGreater(len(of_help), 10)
        self.assertEqual(of_help, of_readme)

    def test_readme_has_the_right_defaults(self):
        help_text = self.verbs3("--help").out
        readme = README.read_text(encoding="utf-8")
        for option in ("--threads", "--part-size", "--duration", "--dc-key"):
            with self.subTest(option):
                in_help = re.search(rf"(?s)\n  {option} .*?default (\w+)",
                                    help_text)
                in_readme = re.search(rf"\n\| `{option} .*Default `?(\w+)",
                                      readme)
                self.assertEqual(in_help[1], in_readme[1])


if __name__ == "__main__":
    unittest.main()
