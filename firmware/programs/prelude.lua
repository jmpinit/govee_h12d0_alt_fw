-- Helpers available to every lighting program (docs/lua-api.md). This runs in
-- the program's sandbox just before the program itself.

-- Colours are {red, green, blue, cool_white, warm_white}, each 0..1 (linear drive).
color = {}
color.off = {0, 0, 0, 0, 0}

function color.rgbw(r, g, b, cw, ww)
  return {r or 0, g or 0, b or 0, cw or 0, ww or 0}
end

function color.rgb(r, g, b)
  return {r or 0, g or 0, b or 0, 0, 0}
end

function color.scale(c, k)
  return {c[1] * k, c[2] * k, c[3] * k, c[4] * k, c[5] * k}
end

function color.mix(a, b, t)
  local u = 1 - t
  return {a[1] * u + b[1] * t, a[2] * u + b[2] * t, a[3] * u + b[3] * t,
          a[4] * u + b[4] * t, a[5] * u + b[5] * t}
end

-- h in degrees, s and v 0..1. Uses only the RGB emitters.
function color.hsv(h, s, v)
  h = (h % 360) / 60
  local i = math.floor(h)
  local f = h - i
  local p, q, t = v * (1 - s), v * (1 - s * f), v * (1 - s * (1 - f))
  local r, g, b
  if i == 0 then r, g, b = v, t, p
  elseif i == 1 then r, g, b = q, v, p
  elseif i == 2 then r, g, b = p, v, t
  elseif i == 3 then r, g, b = p, q, v
  elseif i == 4 then r, g, b = t, p, v
  else r, g, b = v, p, q end
  return {r, g, b, 0, 0}
end

-- Approximate colour temperature. The white emitters are taken as about
-- 2700 K (warm) and 6500 K (cool); below 2700 K red and a little green are
-- blended in. Interpolated in mireds and normalised so the strongest channel
-- equals `level` (default 1). Uncalibrated.
local cct_anchors = {
  {1000, {1, 0.06, 0, 0, 0}},
  {1500, {1, 0.22, 0, 0, 0.25}},
  {2000, {0.6, 0.12, 0, 0, 1}},
  {2700, {0, 0, 0, 0, 1}},
  {4000, {0, 0, 0, 0.55, 0.8}},
  {6500, {0, 0, 0, 1, 0}},
}

function color.cct(kelvin, level)
  level = level or 1
  local a = cct_anchors
  if kelvin <= a[1][1] then return color.scale(a[1][2], level) end
  if kelvin >= a[#a][1] then return color.scale(a[#a][2], level) end
  for i = 1, #a - 1 do
    local k0, k1 = a[i][1], a[i + 1][1]
    if kelvin <= k1 then
      local m, m0, m1 = 1e6 / kelvin, 1e6 / k0, 1e6 / k1
      local c = color.mix(a[i][2], a[i + 1][2], (m - m0) / (m1 - m0))
      local peak = math.max(c[1], c[2], c[3], c[4], c[5])
      return color.scale(c, level / peak)
    end
  end
end

function math.clamp(x, lo, hi)
  if x < lo then return lo elseif x > hi then return hi end
  return x
end

function math.lerp(a, b, t)
  return a + (b - a) * t
end

function math.smoothstep(e0, e1, x)
  local t = math.clamp((x - e0) / (e1 - e0), 0, 1)
  return t * t * (3 - 2 * t)
end

-- Zones for which pred(zone) is true.
function zones.where(pred)
  local out = {}
  for _, z in ipairs(zones.all) do
    if pred(z) then out[#out + 1] = z end
  end
  return out
end

-- coroutine.wrap on top of the sandbox's coroutine.resume, which keeps the
-- CPU budget enforced inside coroutines.
do
  local create, resume, pack, unpack = coroutine.create, coroutine.resume, table.pack, table.unpack
  coroutine.wrap = function(f)
    local co = create(f)
    return function(...)
      local r = pack(resume(co, ...))
      if not r[1] then error(r[2], 2) end
      return unpack(r, 2, r.n)
    end
  end
end
