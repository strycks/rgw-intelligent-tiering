-- SPDX-License-Identifier: LGPL-2.1-or-later
local cfg = {
  enabled = true,
  native_module_path = "/opt/rgw-tiering/rgw_tiering_sender.so",
  socket_path = "/run/rgw-tiering/access.sock",
  max_identity_bytes = 4096,
}

-- Loading and RGW field lookups can both raise errors. Tracking is best effort.
pcall(function()
  if not cfg.enabled or not cfg.native_module_path or cfg.native_module_path == "CHANGE-ME" then
    return
  end
  local loader = package.loadlib(cfg.native_module_path, "luaopen_rgw_tiering_sender")
  if loader then
    loader().record_access(Request, cfg)
  end
end)
