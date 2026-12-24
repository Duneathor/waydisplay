# Threading and buffer ownership

- The **server main thread** owns wlroots, output configuration, scene capture and input injection. Network workers request changes through queues and wakeups.
- **Audio shutdown** belongs to the standalone server. When the first PipeWire stream closes, the capture backend keeps an already loaded D-Bus library mapped so shared state survives plugin teardown. The server deinitializes PipeWire after all captures and workers stop, including on failed startup. It leaves process-wide D-Bus state intact because other libraries can still hold connections during exit.
- The **SDL thread** owns the window, rendering, texture replacement and successful presentation accounting. Network and media workers publish work for it.
- **Tile presentation** claims queued uploads, dirty regions, generations and input metadata under the same content lock before releasing it for SDL. A successful present commits only the claimed generations. Later arrivals stay pending. An ownership change invalidates the old batch, including any attempt to requeue it.
- **Networking** uses bounded queues. TCP owners finish partial writes using the original buffer. The TCP control sender retains encoded tiles through completion. The Linux network worker dispatches complete TCP tiles through the same tile decoder as UDP. UDP send storage remains valid until completion or ring teardown. Cancel work by generation or handle.
- **Resize and reconnect** are generation boundaries. Complete or retire old work before freeing its resources. The viewer keeps the last image during resize and presents matching content before advancing acknowledgements.
- **Locks** protect shared state and consistent snapshots. Follow the lock order in `src/server/wd_server_internal.h`. Hand off expensive work outside producer locks where the owner contract permits it.
- **Full mode** serializes access to each crypto owner. Revoke control before retiring dependent channels and paths. Optional channel recovery still requires the active session binding. [Security ownership](security/specification.md#8-transport-ownership-teardown-and-performance)

See [Testing](testing.md) for regression and sanitizer commands.
