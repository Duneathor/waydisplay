# Threading and buffer ownership

- The **server main thread** owns wlroots, output configuration, scene capture and input injection. Network workers request changes through queues and wakeups.
- The **SDL thread** owns the window, rendering, texture replacement and successful presentation accounting. Network and media workers publish work for it.
- **Networking** uses bounded queues. TCP owners finish partial writes using the original buffer. UDP send storage remains valid until completion or ring teardown. Cancel work by generation or handle.
- **Resize and reconnect** are generation boundaries. Complete or retire old work before freeing its resources. The viewer keeps the last image during resize and presents matching content before advancing acknowledgements.
- **Locks** protect shared state and consistent snapshots. Follow the lock order in `src/server/wd_server_internal.h`. Hand off expensive work outside producer locks where the owner contract permits it.
- **Required mode** serializes access to each crypto owner. Revoke control before retiring dependent channels and paths. Optional channel recovery still requires the active session binding. [Security ownership](security/specification.md#8-transport-ownership-teardown-and-performance)

See [Testing](testing.md) for regression and sanitizer commands.
