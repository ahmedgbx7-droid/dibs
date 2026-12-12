# Termux package

`build.sh` is the Termux package recipe for Dibs.

## Before submitting
1. Tag a release (`git tag v1.3.6 && git push origin v1.3.6`) and publish it on GitHub.
2. Compute the checksum and put it into `TERMUX_PKG_SHA256`:
   `curl -sL https://github.com/ahmedgbx7-droid/dibs/archive/refs/tags/v1.3.6.tar.gz | sha256sum`
3. Test the build with the Termux build environment (see the Termux wiki, "Building packages"):
   `./build-package.sh dibs`

## Where to submit
- **TUR** (Termux User Repository): copy this folder's `build.sh` to `tur/dibs/build.sh` in
  https://github.com/termux-user-repository/tur and open a pull request.
  Users then run `pkg install tur-repo` once, then `pkg install dibs`.
- **Official repository**: copy it to `packages/dibs/build.sh` in https://github.com/termux/termux-packages
  and open a pull request. If accepted, plain `pkg install dibs` works for everyone.

## What the package installs
- `bin/dibs`
- `share/dibs/extensions/*.cpp`: bundled extensions. On the first run Dibs copies them to
  `~/.dibs/extensions`, which is where you add your own.
