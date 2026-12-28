# Unit Tests

Unit tests for the uenv C++ library.

Use the Catch2 C++ unit testing library.

```bash
./test/unit                                 # the default run
./test/unit --list-tests '[.]'              # list the hidden (slow) tests
./test/unit '[stress]'                      # run the stress tests
./test/unit '[stress]' --stress-scale 100   # ... with 100 times the repetitions
```

Stress tests are tagged `[.stress]` and nothing else, and multiply their
repetitions by `test::stress_scale()` from `stress.h`. See "Hidden unit tests"
in `CLAUDE.md` in the root of the repository.
