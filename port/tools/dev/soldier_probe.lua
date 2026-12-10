-- Headless soldier probe (issue 37, 2026-12-10): once a second (game time, edt) logs each soldier's
-- distance to the boy and the boy's captured state, so a run shows without eyes whether soldiers go
-- after the boy. Use: TLG_LUA_INJECT=<this file>, TLG_LUA_INJECT_SCENE=<scene part>, TLG_START_POINT=<stage>:<area>.
-- Lines in the game log start with "soldier probe".
local ls = loadstring or load
local function L(s) local f = ls('--TLGLOG ' .. s) if f then f() end end
local acc, sec = 0, 0
RegisterTick(function(dt, edt)
  acc = acc + (edt or dt or 0)
  if acc < 1 then return end
  acc = acc - 1
  sec = sec + 1
  local ok, err = pcall(function()
    local boy = CharacterMngr:GetPlayerEntity()
    if not boy then return end
    local bp = boy.worldPosition
    local parts, near, cap = {}, 1e9, 0
    for name, s in pairs(CharacterMngr:GetSoldiers() or {}) do
      local e = s.RootEntity
      if e then
        local d = Vector.Distance3(e.worldPosition, bp)
        if d < near then near = d end
        local _, captured = Soldier_GetCapturedPlayer(e)
        if captured then cap = cap + 1 end
        parts[#parts + 1] = string.format('%s=%.1f', tostring(name):gsub('^.*_sol', 'sol'), d)
      end
    end
    table.sort(parts)
    L(string.format('soldier probe t=%d n=%d near=%.1f cap=%d %s', sec, #parts, near, cap, table.concat(parts, ' ')))
  end)
  if not ok then L('soldier probe error: ' .. tostring(err)) end
end)
L('soldier probe armed')
