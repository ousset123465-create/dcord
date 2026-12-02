# DAVE dependency build

Discord voice needs DAVE end-to-end encryption. Run `make dave` from the
repository root after `make deps`. The script builds OpenSSL, mlspp and libdave
for PS5 and host under `.deps/dave/install/{ps5,host}`.

Without those libraries, core builds use a no-DAVE stub and voice joins fail
with close code 4017. Host checks can run with that stub. Release builds require
the real PS5 library.

## Pinned inputs

`build.sh` checks these archive hashes and source pins:

- OpenSSL 3.6.5: SHA-256
  `a2157c2830efdec3788939b00c9b0638306d3f0bbb76dc4832ee503bb397df98`.
- nlohmann/json 3.11.3: SHA-256
  `d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d`.
- mlspp commit `1cc50a124a3bc4e143a787ec934280dc70c1034d`.
- libdave `v1.2.1/cpp`, commit `8de72b1f8a2ac3c5a5270755bb8091a62e3c6169`.

The script is the source of truth for URLs, pins and build flags.

## Patches

`build.sh` applies `patches/*.patch` in order to a copy of mlspp (`build/<target>/mlspp-patched`):

- `0001-mlspp-unmerged-leaf-decap.patch`: cisco/mlspp#473, not merged upstream on 2026-12-02. Without it the
  first UpdatePath after joining a call can fail with `bad_optional_access` (discord/libdave#18).
- `0002-mlspp-name-the-missing-value.patch`: ours. Two empty optionals get an error text.

A newer libdave does not replace 0001: v1.2.2, v1.3.0 and main (b5463c4) pin the same mlspp commit. Drop it
when the mlspp pin contains #473; `tests/voice_dave_commit.c` tells whether it does.

The SHA-256 of the patches is installed as `install/<target>/mlspp-patches.sha256`. Linking `build/dcord.elf`
compares it and stops when the libraries were built without the current patches. After a change here, run
`make dave` (both targets: the host tests link the host libraries).

## A refused commit in the console log

    voice: DAVE ProcessCommit: <reason>
    voice: DAVE commit failed, transition 132
    voice: DAVE refused commit: 1604 bytes, starts 0001000108...

The bytes are the public MLS message (RFC 9420, section 6): version u16, wire format u16 (1 = PublicMessage),
group id (length, bytes), epoch u64, sender type u8 (1 = member), committer leaf u32, authenticated data
(length), content type u8 (3 = commit), then the proposal list (length; 34 bytes for each reference).

## Toolchain and output

The script installs the root `tools/llvm-config` shim into its output `bin/`.
The SDK wrappers use it to locate LLVM. CMake installs libraries in `lib/`,
including on systems that normally use `lib64/`.

Required Perl modules are checked before building:
FindBin, IPC::Cmd, Digest::SHA, File::Compare, File::Copy, Test::More,
Pod::Html and Time::Piece. Install missing build prerequisites on the build host.

Link through `prospero-clang++`. The core uses a linker group containing
`libdave.a`, `libmlspp.a`, `libmls_ds.a`, `libhpke.a`,
`libtls_syntax.a`, `libbytes.a` and `libcrypto.a`.
The PS5 also needs libc++, libc++abi and unwind. libssl is not needed by this link.
Headers are under each target's `include/`; `dave/dave.h` has a C API.

## Probes and validation

`build.sh` builds `probe/dave_probe.c` for each selected target.
Keep that source: it is a dependency of `make dave`.
The probe checks linking and session setup. It does not replace a live encrypted
call test. Root `make test` adds the DAVE session test when host libdave is installed.

A host probe observed `GetPersistedKeyPair: Generic failure` followed by transient
key fallback when persistent keys were disabled. A bogus external sender triggered
an MLS failure callback rather than a crash. These are probe observations,
not release acceptance.
