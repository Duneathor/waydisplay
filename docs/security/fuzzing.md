# Security fuzzing

Patch 43 adds opt-in Clang/libFuzzer targets to the existing fuzz build.
The security implementation is compiled into a separate instrumented static
library with coverage, AddressSanitizer and UndefinedBehaviorSanitizer;
normal runtime targets are not instrumented or changed. OpenSSL itself is
not rebuilt or instrumented by these targets.

| Target | Invariants |
| --- | --- |
| `waydisplay_fuzz_security_replay` | Independent sparse replay oracle, read-only prechecks, duplicate/old/out-of-range rejection, growth without reopening retired numbers |
| `waydisplay_fuzz_security_udp` | Arbitrary envelope parsing and AEAD opening, structured authenticated challenge mutation, failed output suppression, bad-tag cleansing, valid retry and duplicate rejection |

Both targets use bounded inputs. Replay executes at most 512 operations per
input. UDP accepts at most the protocol maximum datagram length. Each UDP
case constructs and destroys synthetic test-only epochs and uses no network
or production credentials. The raw and structured receive cases are isolated.

## Reproduce

With the normal build dependencies and OpenSSL 3.5 or later installed:

```sh
CC=clang CXX=clang++ cmake -S . -B build-fuzz \
  -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_BUILD_FUZZERS=ON
cmake --build build-fuzz --target waydisplay_fuzz_security_replay waydisplay_fuzz_security_udp
python3 tests/security/seed_fuzz_corpus.py build-fuzz/corpus
ASAN_OPTIONS=detect_leaks=1 build-fuzz/waydisplay_fuzz_security_replay \
  build-fuzz/corpus/replay -seed=43 -runs=10000 -max_len=2048
ASAN_OPTIONS=detect_leaks=1 build-fuzz/waydisplay_fuzz_security_udp \
  build-fuzz/corpus/udp -seed=43 -runs=10000 -max_len=65507
```

The seed generator writes only synthetic data. Keep evolving corpora and
crash artifacts outside the source tree. Reproduce a failure by passing its
artifact as the sole positional argument to the corresponding executable.
Longer runs can increase `-runs` or set `-max_total_time`.

## Coverage boundary

The existing adversarial and loss integration regressions remain responsible
for TLS/authentication, binding, rekey transitions, reconnect and completion
ownership. These new fuzz targets do not fuzz those state machines directly,
the production io_uring integration, or the OpenSSL implementation itself.
