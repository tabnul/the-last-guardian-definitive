-- A17 reach (headless): the overlay screen states 3 (TitleLogo), 5 / 6 (Staffroll, StaffrollFly), each for a while, from a game tick.
local function LOG(s) local f = (loadstring or load)('--TLGLOG ' .. s) if f then f() end end
local n = 0
local steps = { {300, 'TitleLogo'}, {900, 'Staffroll'}, {1500, 'StaffrollFly'} }
_A17_OV = function()
  n = n + 1
  for _, s in ipairs(steps) do
    if n == s[1] then
      local ok, e = pcall(Overlay_SetMode, s[2])
      LOG('a17 reach: Overlay_SetMode ' .. s[2] .. ' ' .. tostring(ok) .. ' ' .. tostring(e))
    end
  end
  if n > 2000 then UnRegisterTick(_A17_OV) end
end
RegisterTick(_A17_OV)
LOG('a17 reach: overlay steps armed')
