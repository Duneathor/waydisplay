# Connect two computers

Use two Linux computers on the same private network or connected through a trusted VPN. Start with the [secure connection instructions](../README.md#connect-securely) if both builds support full mode.

## Find the server address

On the server, open its network settings and look for the IPv4 address of the wired or Wi-Fi connection. You can also run `ip -4 -brief addr show scope global` in a terminal. If you see `192.168.1.50/24`, use just `192.168.1.50`. With a VPN, use the server’s VPN address. Use `127.0.0.1` only when both programs run on the same computer.

## If the connection fails

- Leave the server terminal open and wait for `server ready`. Run the client from a different terminal or computer.
- Check the address, port, and security mode on both sides. The default server TCP port is 5000 and the default client UDP port is 6000.
- If there is a firewall, ask its administrator to allow the client to reach the server’s TCP port and allow UDP between the two hosts. The server chooses its UDP port at startup and prints it on the `server ready` line. A TCP-only tunnel cannot carry tiles.
- If the server reports a graphics error, try adding `--compositor-renderer pixman` to its command. If the viewer connects but stays blank, try `--video-mode off` on the client to use tile streaming.
- A message ending in `using nonblocking sockets` means that endpoint fell back after io_uring setup or probing failed. Check for `server ready` and a remote frame before diagnosing a connection failure. Run as a normal user. Only the [ring-specific benchmarks](security/benchmarks.md) require a working ring.

For a server without an attached monitor, use an ordinary Linux login session so it has a user runtime directory. The first launched app defaults to Konsole. Pick a different installed app with `--launch-command` if needed.

See [command-line examples](command-line.md) and [security troubleshooting](security/runtime-configuration.md).
