# Contributing to Dibs

Thanks for your interest! Dibs aims to stay small, fast and dependency-light.

## Build and test

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release && make
cd .. && bash scripts/smoke-test.sh build
```

The smoke test starts a throwaway server and checks that a wrong token gets `401` and that the tools are listed. CI runs the same steps on every push and pull request.

## Guidelines

- Keep the single-binary design and avoid new dependencies unless they are clearly worth it.
- Anything that touches authentication, the safety guard or tunnels needs extra care: describe the threat model in your pull request.
- Quote user-supplied text before it goes into a shell command (see `extensions/speak.cpp` for a `shell_quote` helper).
- New tools or extensions: document them in the README tables.
- One focused change per pull request, with a short description of what and why.

## Security issues

Please do not open public issues for vulnerabilities. See [SECURITY.md](SECURITY.md).
