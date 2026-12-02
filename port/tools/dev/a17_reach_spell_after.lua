-- A17 reach (headless): written into the TLG_LUA_EXEC file once the game is in: SpellSystem:Start SpellDarkDome, End 700 ticks later.
local function LOG(s) local f = (loadstring or load)('--TLGLOG ' .. s) if f then f() end end
local n = 0
_A17_SP2 = function()
  n = n + 1
  if n == 60 then
    local ok, e = pcall(function() return SpellSystem:Start('SpellDarkDome') end)
    LOG('a17 reach: SpellSystem:Start SpellDarkDome ' .. tostring(ok) .. ' ' .. tostring(e) .. ' play ' .. tostring(SpellSystem and SpellSystem.isPlay))
  end
  if n == 400 and not (SpellSystem and SpellSystem.isPlay) then
    local ok, e = pcall(Spell_Start, 'SpellDarkDome')
    LOG('a17 reach: Spell_Start SpellDarkDome ' .. tostring(ok) .. ' ' .. tostring(e))
  end
  if n == 700 then
    local ok, e = pcall(function() return SpellSystem:End() end)
    LOG('a17 reach: SpellSystem:End ' .. tostring(ok) .. ' ' .. tostring(e))
  end
  if n > 3000 then UnRegisterTick(_A17_SP2) end
end
RegisterTick(_A17_SP2)
LOG('a17 reach: spell after-steps armed')
