# Install on Ubuntu

Ubuntu 26.04 includes the optional security backend by default, using the distribution OpenSSL library. Ubuntu 24.04 includes the optional security backend by default, statically linking a private OpenSSL 3.5 LTS build. The system OpenSSL is unchanged. Both default to plaintext connections at runtime; use plaintext only on trusted networks.

Open a terminal in the WayDisplay folder. Install Podman if you do not already have it.

```sh
sudo apt install podman
```

Choose the command for the Ubuntu version where you will install the package.

**Ubuntu 24.04**

```sh
podman build -f packaging/ubuntu/Dockerfile.24.04 --target artifacts --output type=local,dest=./out/24.04 .
sudo apt install ./out/24.04/waydisplay_*.deb
```

**Ubuntu 26.04**

```sh
podman build -f packaging/ubuntu/Dockerfile.26.04 --target artifacts --output type=local,dest=./out/26.04 .
sudo apt install ./out/26.04/waydisplay_*.deb
```

To build either Ubuntu version without the security backend, add `--build-arg WAYDISPLAY_ENABLE_SECURITY=OFF` to the build command. The default build includes `waydisplay-security` for provisioning. See [security configuration](../../docs/security/runtime-configuration.md) for authenticated and encrypted connections.

With Docker, substitute `docker buildx build` for `podman build`.

Use only the package that matches your Ubuntu version. If you build multiple versions of the package, give APT the path to the exact file you want. Install Konsole on the server or use `--launch-command` to choose an installed app.

To try both programs on one computer, start `waydisplay-server --listen-ipv4 127.0.0.1` in one terminal and `waydisplay-client 127.0.0.1` in another. The server uses TCP and UDP 5000. The local viewer automatically advertises a free UDP port if 5000 is taken. [Network setup](../../docs/deployment.md)

The Ubuntu 24.04 build pins OpenSSL 3.5.10; override with `--build-arg OPENSSL_VERSION=3.5.x` for a newer release. Rebuild the package when OpenSSL security updates are published; system OpenSSL updates do not update the statically linked copy.
