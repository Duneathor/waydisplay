# Install on Ubuntu

This recipe builds the server and client in plaintext mode. Use them on the same computer or a trusted network. For required security, use the [manual build](../../BUILDING.md#manual-build-with-secure-mode).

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

Use only the package that matches your Ubuntu version. If you build multiple versions of the package, give APT the path to the exact file you want. Install Konsole on the server or use `--launch-command` to choose an installed app.

To try both programs on one computer, start `waydisplay-server --listen-ipv4 127.0.0.1` in one terminal and `waydisplay-client 127.0.0.1` in another. [Network setup](../../docs/deployment.md)
