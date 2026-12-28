-- The manual scene: a palette of up to 16 colours and a palette index for
-- every zone, packed into string mailboxes by the home web app
-- (docs/home-app.md#mailboxes).
--
--   pal1..pal4  four colours each, 15 hex digits per colour: five channels
--               (R, G, B, cool white, warm white) of 3 digits, linear 000-fff
--   map         60 hex digits, the palette index (0-f) of zones 1-60
--
-- Short strings leave the remaining colours off and zones on palette 0.

local M = {}

M.inputs = {
  map = {"string", maxlen = 60, default = string.rep("0", 60)},
  pal1 = {"string", maxlen = 60, default = "000000000000fff"},   -- palette 0: warm white
  pal2 = {"string", maxlen = 60, default = ""},
  pal3 = {"string", maxlen = 60, default = ""},
  pal4 = {"string", maxlen = 60, default = ""},
}

local sub, byte = string.sub, string.byte

local function hex_color(s, at)
  local c = {}
  for ch = 1, 5 do
    local i = at + (ch - 1) * 3
    local v = (tonumber(sub(s, i, i + 2), 16) or 0) / 4095
    if v < 0 then v = 0 elseif v > 1 then v = 1 end
    c[ch] = v
  end
  return c
end

local function digit(b)
  if not b then return 0 end
  if b >= 48 and b <= 57 then return b - 48 end      -- 0-9
  if b >= 97 and b <= 102 then return b - 87 end     -- a-f
  if b >= 65 and b <= 70 then return b - 55 end      -- A-F
  return 0
end

-- Decode the mailboxes. Returns
--   base[id]  the colour of zone id, with the outer ring scaled by outer_gain
--   groups    {{zones = {...}, color = c}, ...}: zones sharing a colour, so a
--             still scene takes one fade() per group
-- Calls pause() every 10 zones: decoding all 60 with 16 colours is about 5 ms
-- on the lamp.
function M.decode(outer_gain, pause)
  local pal, outer_pal = {}, {}
  local function palette(idx)          -- decoded on first use: most scenes use a few colours
    local c = pal[idx]
    if not c then
      local str = inputs["pal" .. (idx // 4 + 1)]
      local at = (idx % 4) * 15 + 1
      c = #str >= at + 14 and hex_color(str, at) or color.off
      pal[idx] = c
    end
    return c
  end
  local map = inputs.map
  local base, by_key, groups = {}, {}, {}
  for id = 1, zones.count do
    local z = zones.all[id]
    local idx = digit(byte(map, id))
    local key, c
    if z.chain == "outer" then
      key = idx + 16
      c = outer_pal[idx]
      if not c then
        c = color.scale(palette(idx), outer_gain)
        outer_pal[idx] = c
      end
    else
      key, c = idx, palette(idx)
    end
    base[id] = c
    local g = by_key[key]
    if not g then
      g = {zones = {}, color = c}
      by_key[key] = g
      groups[#groups + 1] = g
    end
    local gz = g.zones
    gz[#gz + 1] = z
    if pause and id % 10 == 0 then pause() end
  end
  return base, groups
end

-- The concentric rings, each ordered by angle so they all turn the same way:
-- front centre (2), front middle (8), front edge (18), outer ring (20), back
-- ring (12).
local function ring(pred)
  local r = zones.where(pred)
  table.sort(r, function(a, b) return a.angle < b.angle end)
  return r
end

M.rings = {
  ring(function(z) return z.chain == "front" and z.index >= 26 end),
  ring(function(z) return z.chain == "front" and z.index >= 18 and z.index < 26 end),
  ring(function(z) return z.chain == "front" and z.index < 18 end),
  ring(function(z) return z.chain == "outer" end),
  ring(function(z) return z.chain == "back" end),
}

return M
