# WayDisplay

WayDisplay lets you open Linux apps on one computer and use them from another. The **server** runs the apps. The **client** shows them and sends your keyboard and mouse input. You can also run both on one computer.

## Install

On Arch Linux, open a terminal in the WayDisplay folder and run these commands as your normal user. The installer may ask for your system password to install packages.

```sh
cd packaging/arch
makepkg -si
```

Install on both computers. For other distributions or a manual build, see [Install from source](BUILDING.md).

## Connect securely

Run these commands once on the **server** as the same Linux user who will start WayDisplay. Choose a WayDisplay password when prompted. The fingerprint is the long line that identifies your server.

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
```

If the identity already exists, reuse it. Start the server in that terminal and leave it running. Replace `192.168.1.50` in the commands with your server’s IPv4 address. Use `127.0.0.1` when both programs run on the same computer.

```sh
waydisplay-server --security required --listen-ipv4 192.168.1.50
```

On the **client**, open a terminal. Replace `PASTE_FINGERPRINT_HERE` with the full fingerprint you read on the server, including the text before the colon. You only need to run the `trust` command once for that address and port.

```sh
waydisplay-security trust 192.168.1.50:5000 PASTE_FINGERPRINT_HERE
waydisplay-client 192.168.1.50 --security required
```

Enter your WayDisplay password when the client asks. The terminal hides what you type. The default app is Konsole. Press **Ctrl+Alt+right-click** inside the viewer to reopen it or launch a different app on the server.

### Change the WayDisplay password

On the server, run `waydisplay-security set-password` and enter the new password twice. Stop the server with **Ctrl+C**, start it again with the same command, then reconnect with the new password. Clients keep the same fingerprint.

## Get help

- [Security setup and troubleshooting](docs/security/runtime-configuration.md)
- [Where to find the server address and how to connect across a network](docs/deployment.md)
- [Command-line options](docs/command-line.md)
- [Security model and reporting](SECURITY.md)
- [Developer reference and tests](docs/architecture.md)
