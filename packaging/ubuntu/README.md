# Ubuntu Debian package builds

Run from the **WayDisplay repository root**. Both Dockerfiles use the current local checkout as their source; uncommitted changes are included unless excluded by `.dockerignore`.

```sh
podman build -f packaging/ubuntu/Dockerfile.24.04 --target artifacts --output type=local,dest=./out/24.04 .
podman build -f packaging/ubuntu/Dockerfile.26.04 --target artifacts --output type=local,dest=./out/26.04 .
```

Install only on the matching Ubuntu release with `sudo apt install ./out/24.04/waydisplay_*.deb` or `./out/26.04/waydisplay_*.deb`. The package installs source-built libraries under `/opt/waydisplay/lib` and relies on APT for system libraries.

`WAYDISPLAY_REF` is retained for compatibility but the source is now the local build context; select the desired Git revision before building.

The Noble build is not yet verified end-to-end.
