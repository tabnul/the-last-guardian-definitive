-- A17 reach (headless): written into the TLG_LUA_EXEC file once the game is in (the file reruns on change): title logo, staff roll, staff roll fly.
local function LOG(s) local f = (loadstring or load)('--TLGLOG ' .. s) if f then f() end end
local n = 0
local steps = { {30, 'TitleLogo'}, {700, 'Staffroll'}, {1400, 'StaffrollFly'} }
_A17_OV2 = function()
  n = n + 1
  for _, s in ipairs(steps) do
    if n == s[1] then
      local ok, e = pcall(Overlay_SetMode, s[2])
      LOG('a17 reach: Overlay_SetMode ' .. s[2] .. ' ' .. tostring(ok) .. ' ' .. tostring(e))
    end
  end
  if n > 3000 then UnRegisterTick(_A17_OV2) end
end
RegisterTick(_A17_OV2)
LOG('a17 reach: overlay after-steps armed')
