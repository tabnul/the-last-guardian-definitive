-- A17 reach (headless): a spell started from a game tick (SpellSystem:Start, the Lua side of the spell task), then the native start if the
-- Lua one is refused.
local function LOG(s) local f = (loadstring or load)('--TLGLOG ' .. s) if f then f() end end
local n = 0
_A17_SP = function()
  n = n + 1
  if n == 300 then
    local ok, e = pcall(function() return SpellSystem:Start('SpellDarkDome') end)
    LOG('a17 reach: SpellSystem:Start SpellDarkDome ' .. tostring(ok) .. ' ' .. tostring(e) .. ' play ' .. tostring(SpellSystem.isPlay) ..
        ' config ' .. tostring(GameConfig and GameConfig.spellSystem))
  end
  if n == 400 and not SpellSystem.isPlay then
    local ok, e = pcall(Spell_Start, 'SpellDarkDome')
    LOG('a17 reach: Spell_Start SpellDarkDome ' .. tostring(ok) .. ' ' .. tostring(e))
  end
  if n > 1600 then UnRegisterTick(_A17_SP) end
end
RegisterTick(_A17_SP)
LOG('a17 reach: spell armed')
