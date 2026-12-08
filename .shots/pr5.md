The branch that was merged as #21 has never actually compiled its client: this
sandbox cannot fetch GitHub release assets, so `bridge.cpp` and `main.cpp` were
written against the API the markup compiler describes, not against a compiler.
This PR is the result of building it for real, on CI, plus the CI that does it.

### The build now runs on every push

`.github/workflows/build.yml` used to be manual-only and published nothing. It
runs on pushes to `main`, on pull requests and on tags:

* fetch `Slint-cpp-1.19.1-Linux-x86_64.tar.gz` (and the separately published
  markup compiler, if a release does not carry one),
* build `claycord-engine` first - it needs no Slint at all,
* `--self-test`,
* build `claycord`,
* `make check-ui` (markup -> C++, diffed against the bridge),
* `tests/e2e.sh` against the mock (TLS, chunked REST, gateway, saved login),
* a windowed run under Xvfb, **with a screenshot** of what it drew,
* package `claycord-linux-x86_64.tar.gz`: both binaries, `libslint_cpp.so`,
  the README and the screenshot; `v*` tags attach it to the release.

Green run: [48081324012](https://github.com/monsef64/Claycord/actions/runs/48081324012).

### Three things the first real compile found

1. **Headers.** The release archive keeps them in `include/slint/`, and the
   generated code says `#include <slint.h>` - the build died on the first file.
   Both layouts are on the include path; the workflow prints the archive layout
   as an annotation so a future release that moves things is obvious.
2. **Generated names.** `Mode` is PascalCase (`Mode::Discord`, not
   `Mode::discord`); `SharedString` converts to `std::string_view`, not to
   `std::string` (`.str()` does not exist); `ComponentHandle` has no default
   constructor, so the window is created in the member initialiser list.
3. **libinput.** On 24.04 the link stopped on
   `libinput_event_touch_get_time_usec`, which libinput 1.25 removed and the
   Slint archive still references. The job runs on 22.04 - the distribution the
   archive is built against - rather than papering over it with
   `--allow-shlib-undefined`.

Also: the client now links with `-rpath '$ORIGIN'` as well as the Slint
directory, so an unpacked tarball finds its own `libslint_cpp.so`.

It builds, links, opens a window under Xvfb, renders, and passes the engine
checks, the markup/bridge check and the end-to-end test. `main` does not: it has
the pre-fix bridge.
