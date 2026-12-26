-- SPDX-License-Identifier: LGPL-2.1-or-later
local module, path, script = ...
local record = assert(package.loadlib(module, "luaopen_rgw_tiering_sender"))().record_access
local cfg = {socket_path=path, max_identity_bytes=4096}

local function request(op, method, status, instance, params)
  return {
    Bucket={Id="b", Name="n", Tenant="mytenant",
            PlacementRule={Name="intelligent-tiering", StorageClass="COLD"}},
    HTTP={Method=method or "PUT", Parameters=params or {}},
    RGWOp=op or "put_obj", Response={HTTPStatusCode=status or 200},
    Object={Name="test-file.txt", Instance=instance or ""},
  }
end

local function expect(req, code, config, err)
  local ok, actual, number = record(req, config or cfg)
  assert(actual == code and ok == (code == "sent"), actual .. " expected " .. code)
  assert(number == (err or 0))
  if ok then
    local version = req.Object.Instance
    check_packet(req.Object.Name, version == "null" and "" or version, req.Bucket.Tenant or "")
  end
  check_packet()
end

local function forbidden() error("unexpected field lookup") end
for _, target in ipairs({"default-placement", "Intelligent-Tiering"}) do
  local bucket = setmetatable({PlacementRule={Name=target}}, {__index=forbidden})
  expect(setmetatable({Bucket=bucket}, {__index=forbidden}), "skipped")
end

for _, row in ipairs({
  {"get_obj","GET",200}, {"get_obj","gEt",206}, {"put_obj","PUT",200},
  {"copy_obj","PUT",200}, {"copy_obj","PUT",200,"vc1"},
  {"complete_multipart","POST",200,"",{uploadId="u"}},
  {"complete_multipart","POST",200,"vm1",{uploadId="u"}},
  {"put_obj","PUT",200,"null"}, {"put_obj","PUT",200,"abc"},
}) do
  local req = request(table.unpack(row))
  if row[4] ~= "abc" then req.Bucket.Tenant = "" end
  expect(req,"sent")
end
expect(request(),"sent")

for _, row in ipairs({
  {"get_obj","HEAD"}, {"get_obj","POST"}, {"get_obj","GET",304}, {"get_obj","GET",404},
  {"put_obj","PUT",403}, {"put_obj","PUT",200,"",{uploadId="u"}},
  {"copy_obj","PUT",403}, {"copy_obj","PUT",404}, {"copy_obj","POST"},
  {"complete_multipart","POST",400,"",{uploadId="u"}}, {"complete_multipart","PUT"},
  {"post_obj","POST",200}, {"post_obj","POST",201}, {"post_obj","POST",204},
  {"init_multipart","POST"}, {"abort_multipart","DELETE",204}, {"list_multipart","GET"},
  {"delete_obj","DELETE",204}, {"multi_object_delete","POST"}, {"get_obj_tags","GET"},
  {"put_obj_tags","PUT"}, {"get_acls","GET"}, {"PUT_OBJ","PUT"}, {"put_obj","PUT",206},
}) do
  expect(request(table.unpack(row)), "skipped")
end

for _, upload in ipairs({"", false}) do
  expect(request("put_obj", "PUT", 200, "", {uploadId=upload}), "skipped")
end
for _, status in ipairs({"200", 200.0, 200.5, true}) do
  expect(request("get_obj", "GET", status), tonumber(status) == 200 and "sent" or "skipped")
end
for _, limit in ipairs({0, -1, 5000, 20.5, "20"}) do
  expect(request(), "sent", {socket_path=path, max_identity_bytes=limit})
end
expect(request(), "invalid_socket_path", {socket_path=path.."\0ignored"})

local req = request()
req.Bucket.Id, req.Bucket.Marker = "", "b"
expect(req,"sent")
expect(req,"invalid_socket_path",{socket_path="relative"})
expect(req,"socket_path_too_long",{socket_path="/"..string.rep("a",107)})
expect(req,"encode_error",{socket_path=path,max_identity_bytes=1},8)
req.Object.Name = "bad\255key"
expect(req,"encode_error",cfg,15)
assert(select(2, record()) == "invalid_arguments")
assert(select(2, record({},false)) == "invalid_arguments")

local loadlib = package.loadlib
package.loadlib = forbidden
local source = assert(io.open(script)):read("*a")
assert(load(source:gsub("enabled = true","enabled = false",1) .. "\n"))()
package.loadlib = loadlib
assert(loadfile(script))()
for _, result in ipairs({false, {}}) do
  local called = false
  package.loadlib = function()
    return function()
      called = true
      return result
    end
  end
  assert(loadfile(script))()
  assert(called)
end
Request = setmetatable({}, {__index=forbidden})
package.loadlib = function() return loadlib(module, "luaopen_rgw_tiering_sender") end
assert(loadfile(script))()
package.loadlib = loadlib

local operations = {
  {"get_obj", "GET"}, {"put_obj", "PUT"}, {"copy_obj", "PUT"}, {"complete_multipart", "POST"},
}
local fields = {
  "Bucket", "Bucket.PlacementRule", "Bucket.PlacementRule.Name", "Bucket.PlacementRule.StorageClass",
  "RGWOp", "HTTP", "HTTP.Method", "HTTP.Parameters", "HTTP.Parameters.uploadId", "Response",
  "Response.HTTPStatusCode", "Bucket.Tenant", "Bucket.Id", "Bucket.Marker", "Bucket.Name",
  "Object", "Object.Name", "Object.Instance", "cfg.socket_path", "cfg.max_identity_bytes",
  "cfg.enabled", "cfg.native_module_path",
}
local nul = "/bad\0value"
local values = table.pack(nil, false, 5000, {}, forbidden, nul)
local ignored = {
  ["Bucket.PlacementRule.StorageClass"]=true, ["HTTP.Parameters"]=true,
  ["cfg.max_identity_bytes"]=true, ["cfg.enabled"]=true, ["cfg.native_module_path"]=true,
}

local function expected(op, field, value)
  if field == "cfg.socket_path" then return "invalid_socket_path" end
  if ignored[field] or (field == "Bucket.Tenant" and value == nil) or
      (field == "HTTP.Parameters.uploadId" and (op ~= "put_obj" or value == nil)) then
    return "send_error"
  end
  if value == nul and (field == "Bucket.Tenant" or field == "Bucket.Id" or
      field == "Bucket.Marker" or field == "Bucket.Name" or field == "Object.Name" or
      field == "Object.Instance") then
    return "encode_error"
  end
  return "skipped"
end

function exercise(i)
  local value = values[1 + i % values.n]
  local field = fields[1 + (i // values.n) % #fields]
  local operation = operations[1 + (i // values.n // #fields) % #operations]
  local r = request(table.unpack(operation))
  local c = {socket_path=path..".absent", max_identity_bytes=4096}
  if field == "Bucket.Marker" then r.Bucket.Id = nil end
  local parent, name = r, field
  while name:find("%.") do
    local part, rest = name:match("^([^.]+)%.(.*)$")
    parent, name = part == "cfg" and c or parent[part], rest
  end
  parent[name] = value
  local ok, code, number = record(r, c)
  assert(not ok and code == expected(operation[1], field, value), field .. ": " .. code)
  if code == "send_error" then
    assert(number > 0)
  else
    assert(number == (code == "encode_error" and 4 or 0))
  end
end
