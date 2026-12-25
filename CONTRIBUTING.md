# Contributing

## Where things are

| Directory | Contents |
|---|---|
| `src/` | The program. The comment at the top of each header says what the file is for. |
| `tests/*_test.cc` | Tests of single parts, with stand-ins for the NIC and the store. |
| `tests/cli/` | Tests of the whole program against an S3 server that can misbehave. |
| `tests/hardware/`, `tests/store.sh` | Tests that need a real NIC and a real bucket. |
| `packaging/` | The release archive: how it is built and checked. |

`main.cc` starts a command (`check`, `cp`, `sync` or `bench`). The command describes its work as a `Source`, which the
`Engine` gives to its workers. A worker has several slots. Each has one buffer and one request at a time.

## Before you commit

```bash
pip install -r scripts/requirements.txt   # clang-format, clang-tidy, cpplint, shellcheck, shfmt and yapf
scripts/format.sh                         # changes the layout; --check only looks
cmake -S . -B build && cmake --build build -j
scripts/lint.sh build                     # checks the rules of the style guides
ctest --test-dir build --output-on-failure -j8
```

GitHub runs the same for every push, and the tests again with the address, undefined behavior and thread sanitizers.
Nothing may be left: no warning, no finding, no skipped test.

A change in behavior needs a test that fails without it. If users can see the change, the README needs it too.

## Style

The code follows the style guides of Google for [C++](https://google.github.io/styleguide/cppguide.html),
[Python](https://google.github.io/styleguide/pyguide.html) and
[shell](https://google.github.io/styleguide/shellguide.html). These are the exceptions, and there are no others.

### Exceptions

The guide advises against C++ exceptions, mainly because old code isn't ready for them. There is no old code here, and
almost every error ends the command. So verbs3 uses them, with these rules:

- There are three: `Error` for the user, `Interrupted` for Ctrl-C, and `OutcomeUnknown` if nobody can say whether a
  write took place. The last two are kinds of `Error`. The standard library adds its own, such as `std::bad_alloc`.
- They are for what ends the work at hand. An expected outcome is a return value: a `std::optional`, or the
  `S3Response` that a retry looks at.
- Functions that can throw say so in the comment at their declaration.
- None leaves a thread. Every thread hands them to `RunState::Contain()`, and the command throws the first one again
  when all threads have ended.
- None goes through a C library. The callbacks of libcurl catch them, and `S3Connection` reports them later.
- No destructor throws. What has to be released has an owner whose destructor does that.
- `main()` catches everything, and turns it into a message and an exit code.

### Smaller exceptions

- **Sizes and counts are unsigned** (`size_t`, `uint64_t`), although the guide prefers signed numbers. They come from
  and go to interfaces that want it so: the standard library, POSIX, libcurl and the RDMA libraries.
- **Output goes through `printf`** and `StrFormat()`, which the compiler checks. The guide prefers `absl::StrFormat`,
  but Abseil would be the largest dependency for the smallest gain.
- **`long`** occurs once, as `CurlLong`, because libcurl takes the values of its options that way.
- **Two extensions of the compiler** are in use: the attribute `gnu::format`, which makes the compiler check the
  arguments of `StrFormat()`, and `__asm__` in `tests/support/failures.cc`, which names a function of the standard
  library that a test replaces.
- **`interrupted`** is the only global variable that changes. A signal handler can't reach anything else.
- **The tests have their own small framework** (`tests/support/testing.h`), so that building them needs nothing that
  the program doesn't need. `TEST`, `EXPECT`, `EXPECT_EQ` and `EXPECT_ERROR` are the only macros.
- **Markdown, CMake and YAML** have lines of up to 120 columns. Google has no guide for the last two.

## Rules for the RDMA code

- A buffer that was in a failed request is never used again, and its address never gets registered again. The server can
  still access it. `SlotBuffer` and `TransferBuffer` take care of that.
- verbs3 never falls back to TCP on its own.
- Success is what the reply and the buffer prove, and not what the status alone says.
- The code comes from the published descriptions in the README. Don't add code by NVIDIA, or anything that was learned
  by taking NVIDIA's libraries apart.
