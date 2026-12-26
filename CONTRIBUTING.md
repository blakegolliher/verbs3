# Contributing

## Where things are

| Directory | Contents |
|---|---|
| `src/` | The program. The first comment in each header says what the file is for. |
| `tests/*_test.cc` | Tests of single parts. |
| `tests/support/` | What these tests share, such as the stand-ins for the NIC and the store. |
| `tests/cli/` | Tests of the whole program against an S3 server that can misbehave, and of the scripts. |
| `tests/hardware/`, `tests/store.sh` | Tests that need a real NIC and a real bucket. |
| `tests/flaky_proxy.py`, `tests/ignores_token.py` | Servers with defects, for `tests/store.sh`. |
| `packaging/` | The release archive: how it is built and checked. |
| `scripts/` | Tools for the work on the code: they look for missing packages, format and check. |

`main.cc` starts a command (`check`, `cp`, `sync` or `bench`). The command describes its work as a `Source`, which the
`Engine` gives to its workers. A worker has several slots. Each has one buffer and one request at a time.

## Before you commit

```bash
pip install -r scripts/requirements.txt   # the programs that the two scripts run; needs Python 3.11
scripts/format.sh                         # changes the layout; --check only looks
cmake -S . -B build && cmake --build build -j
scripts/lint.sh build                     # checks the rules of the style guides
ctest --test-dir build --output-on-failure -j8
```

GitHub runs the same for every push, and the tests again with the address, undefined behavior and thread sanitizers.
Nothing may be left: no warning, no finding, no skipped test. There is one exception: `memory_limits_test` can skip a
part of its work where the system lets only root enter a user namespace. GitHub runs that test once more as root.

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
  `S3Response` that a retry looks at. The tests have one more, `Skipped`, which only their framework sees.
- Functions that can throw say so in the comment at their declaration.
- None leaves a thread. The threads of the engine hand them to `RunState::Contain()`, and the command throws the first
  one again when all threads have ended. The only other thread measures the CPU use, and calls nothing that throws.
- None goes through a C library. The callbacks of libcurl catch them, and `S3Connection` reports them later.
- No destructor throws. What has to be released has an owner whose destructor does that.
- `noexcept` marks functions that an exception must not leave, because a thread, a C library or a cleanup is behind
  them. The guide wants it mainly for speed.
- `main()` installs the signal handlers, and then turns every `std::exception` into a message and an exit code. The
  code throws nothing else.

### Smaller exceptions

- **Sizes and counts are unsigned** (`size_t`, `uint64_t`), although the guide prefers signed numbers. They come from
  and go to interfaces that want it so: the standard library, POSIX, libcurl and the RDMA libraries.
- **Output goes through `printf`** and `StrFormat()`, which the compiler checks. The guide prefers `absl::StrFormat`,
  but Abseil would be the largest dependency for the smallest gain.
- **`long`** occurs once, as `CurlLong`, because libcurl takes the values of its options that way.
- **Extensions of the compiler and the linker.** The program uses one: the attribute `gnu::format`, which makes the
  compiler check the arguments of `StrFormat()`. The tests replace functions to make them fail or to do without a NIC:
  those of the system with names like `__wrap_` and `__real_`, and with `__asm__` in `tests/support/failures.cc`,
  `bind()` with `dlsym()` in `tests/route_test.cc`, and three of the program with `--allow-multiple-definition` in
  `tests/rdma_commands_test.cc`.
- **Global state.** `interrupted` is the only global variable of the program that changes, because a signal handler
  can't reach anything else. Two functions keep something that changes between their calls: the next stamp
  (`src/arrival.cc`), and the buffers that the server could still access (`src/buffer.cc`). Two more do something only
  once: they load the RDMA libraries (`src/verbs_loader.cc`) and initialize libcurl (`src/s3_connection.cc`). In the
  tests, what replaces a function or is called through a plain pointer has global state, because there is no object that
  could hold it. So does their framework, with the list of the tests and the number of failures.
- **The tests have their own small framework** (`tests/support/testing.h`), so that building them needs nothing that
  the program doesn't need. `TEST` and those that start with `EXPECT` are the only macros, except `VERBS3_VERSION`,
  through which CMake passes the version to `src/main.cc`.
- **The Python tests have no type annotations.** The modules that they share have them (`cli_test.py`, `fake_s3.py` and
  the two servers), and `.mypy.ini` makes `scripts/lint.sh` insist on it.
- **Nested functions in the Python tests.** What the fake store or a running program shall do at a certain moment stands
  in the test that needs it, also if the function uses nothing of that test but `self`.
- **Some shell scripts have more than 100 lines.** They mostly start other programs and look at the results, for which a
  shell needs less code than any other language.
- **Markdown, CMake, YAML and the files for the container** have lines of up to 120 columns. Google has no guide for the
  last three. Tables, addresses and the output of programs can be longer.

## Rules for the RDMA code

- A buffer that was in a failed request is never used again, and its address never gets registered again. The server can
  still access it. `SlotBuffer` and `TransferBuffer` take care of that.
- verbs3 never falls back to TCP on its own.
- Success is what the reply and the buffer prove, and not what the status alone says.
- The code comes from the published descriptions in the README. Don't add code by NVIDIA, or anything that was learned
  by taking NVIDIA's libraries apart.
