# Publish WayDisplay on GitHub

The [release workflow](../.github/workflows/release.yml) builds x86-64 packages
from the checked-out commit. Pushing a matching version tag publishes a GitHub
Release after all packaging jobs and the Windows startup check pass. Ordinary
branch pushes and pull requests do not publish releases.

## First run

1. Commit the workflow and packaging files to the default branch. Enable GitHub
   Actions in **Settings → Actions → General**. Allow the official checkout
   and artifact actions. The publish job requests `contents: write` on the
   built-in `GITHUB_TOKEN`. No personal token is needed.
2. In **Actions → WayDisplay release → Run workflow**, select the branch and
   run it. This builds and tests packages without publishing. Download test
   packages under **Artifacts** on the run page for seven days.
3. Check the separate **WayDisplay CI** run for the commit. Restrict creation
   and updates of `v*` tags to trusted maintainers using a tag ruleset.

## Publish a version

Change only [VERSION](../VERSION) at the repository root. It contains one
`X.Y.Z` number without a leading `v`. Linux and Windows CMake, Arch, EL9,
both Ubuntu packages and the release workflow read this file. For example,
to prepare version 0.1.1 from a clean checkout, run

```sh
echo 0.1.1 > VERSION
git commit -m "Release $(cat VERSION)" -- VERSION
git push
```

After CI passes, tag the tested commit from the same checkout.

```sh
tag="v$(git show HEAD:VERSION)"
git tag -a "$tag" -m "WayDisplay $tag"
git push origin "refs/tags/$tag"
```

Let the workflow create the release. Creating a release manually for the
same tag can leave the publish job with an existing release and no way to
attach its assets. If that happens, check that the tag points at the tested
commit and attach the matching build artifacts to the existing release.
Keep Linux and Windows binaries on the same application protocol version.

Push the tag from your own checkout. Tags created using another workflow's
default token do not trigger a push workflow. A version mismatch stops the
build. Use **Actions** to inspect failures. A failed build can be rerun for
the same commit. If the source needs a fix, ship it under a new version.

Arch `pkgrel` and RPM `Release` are packaging revisions. Change them separately
when repackaging the same upstream version. The EL9 build renders the spec
before dependency resolution and stores the concrete version in the SRPM.
For a local Ubuntu packaging revision you can pass
`--build-arg WAYDISPLAY_PACKAGE_VERSION=0.1.1-2`.

The supported Ubuntu releases are listed once in `jobs.version.outputs.ubuntu`
in the workflow. Each target needs its own `packaging/ubuntu/Dockerfile.X.Y`.
The build matrix, release notes and download checks use that same list.

Find the downloads under **Releases → Assets** or at
`https://github.com/OWNER/REPO/releases/latest`. GitHub also offers source
archives for the tagged commit.

| Download | Contents |
| --- | --- |
| Ubuntu 24.04 and 26.04 DEBs | One DEB per Ubuntu release, each containing the client and server |
| Windows x64 ZIP | Unsigned portable client with SDL3 and FFmpeg DLLs, codec sources, notices and setup guide. Extract it before starting the EXE. |
| EL9 x86_64 RPM | Client and server for Rocky Linux and RHEL 9.9. Check the [system-wide io_uring change](../packaging/rhel/README.md) before installation. |
| EL9 sources archive | Source RPMs, dependency sources, input manifest and validation log |
| SHA256SUMS | Digests of the downloads above |

The Windows build uses the MinGW Dockerfile on Ubuntu. A Windows runner
extracts the ZIP and runs the executable with `--help`. Test interactive
display, input and security on a desktop before announcing a release.

## Choose the EL9 builder

The default uses Rocky Linux 9.9 in Docker on a GitHub-hosted runner. Rocky
and RHEL use the same RPM spec. The release notes identify the builder.
This path tests on Rocky and needs no Red Hat credentials.

For a native RHEL build, use an isolated, subscribed x86-64 RHEL runner with
Podman and the [required repositories](../packaging/rhel/README.md). Give
the runner the label `waydisplay-rhel9`. Restrict its runner group to this
trusted workflow and protected refs. Never expose a subscribed runner to
untrusted pull requests. If you cannot isolate the runner, keep the default.

Set the repository variable `WAYDISPLAY_NATIVE_RHEL` to `true` in **Settings
→ Secrets and variables → Actions → Variables**. Both manual and tagged runs
will then use the RHEL Dockerfile and validate the RPM on RHEL. Leave
subscription credentials on the runner. Remove the variable to return to
Rocky builds.
