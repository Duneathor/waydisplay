# Protocol overview

Both peers must use compatible builds. The application protocol is version 2. Required mode adds a separately versioned security layer. See `include/waydisplay/wd_protocol.h` and the protocol codec for exact field layouts and validation.

1. The control connection selects display geometry, tile parameters, link limits, and media capabilities.
2. The client binds input and selection channels and any negotiated video and audio channels.
3. UDP carries tile fragments. Control summaries identify the tile generations that should be visible. The client requests repair when fragments or tiles are missing.
4. A resize advances the content epoch. The client rejects older content, keeps its last image, and reports presentation after the new content reaches SDL.

The server can receive session-bound launch requests. Those commands run in its compositor environment as the server user. In required mode all traffic is authenticated. In plaintext mode session identifiers keep application messages associated with their session.

See [security protocol v1](security/specification.md) for cryptographic framing, channel binding, UDP validation and rekeying.
