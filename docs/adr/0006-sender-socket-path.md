# Reject embedded NUL bytes in sender socket paths

The original sender copied the entire Lua string into the Unix socket address.
The kernel treated the first NUL as the end of the pathname, so a malformed
configuration could deliver an event to a different socket.

The sender now returns `invalid_socket_path` before opening a socket if the
configured path contains a NUL. The S3 request still succeeds.
