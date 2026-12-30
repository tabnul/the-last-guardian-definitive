#include <thread>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: the game's Lua loadbuffer (HavokScript) is redirected here (src/probe.c,
// install_lua_hook). utils.lua gets a tick that loads "--TLGSET" every 15 frames; that chunk
// is replaced by code applying the Effects settings to the game's post-process objects, so
// menu changes apply live, plus the Lab rows (tlg_lab.h). "--TLGLOG <text>" chunks print <text>
// (data out of Lua; "fun tricos <n>" reports the Extras tab's Trico count); "--TLGVAL <row> <value>" chunks report a Lab row's game value;
// "--TLGLOADED" marks the end of a stage load.
// The settings code compiles into a function the tick keeps and runs every time; it is sent
// again only when its text changes, so a tick compiles nothing and creates few strings.
#include "common/path_util.h"
#include "tlg_fun.h"
#include "tlg_fun_points.h"
#include "tlg_keycaps.h"
#include "tlg_lab.h"
#include "tlg_overlay.h"
#include "tlg_settings.h"
#include "tlg_toggles.h"
#include "tlg_trophy.h"
#include "video_core/renderer_vulkan/shader_list.h"
#include "video_core/renderer_vulkan/shader_recipe.h"
#include "native/native_vkb.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_shader_prebuild.h"
#include "../tlggpu.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

// Set by src/probe.c once the physics world moves by the frame's exact time.
extern "C" volatile unsigned char tlg_physics_exact = 0;
// Set by native/native_game_time.cpp when its game step hook runs.
extern "C" volatile unsigned char tlg_step_hook_live = 0;

namespace {
using LoadFn = int(__attribute__((sysv_abi))*)(void*, void*, const char*, uint64_t,
                                                const char*);
LoadFn original;

// Issue 365: our look settings that scale values of the game's environment objects (the post-effect
// object: bloom, SSAO, SSR, motion blur, vignette, sharpen, fog distance, haze fringe; the shadow
// object: shadow distance, lite shadows) are applied at the moment the game writes those objects.
// The game writes them in its area functions of the lights script (environment, light, cutscene
// cut and the delayed event step, which also runs the area's own extra function); area volumes,
// cutscenes and events all go through them. GameEdits wraps these four to call _TLGAREA, which
// the settings chunk defines (function Area). Before, our value came back only with the next
// settings tick (every 15 frames): for that time the game's own values were drawn, and tree
// shadows (Deck and Low-end PC presets) jumped out and back in. Other writers (stage scripts)
// are still caught by the tick. TLG_LEGACY_AREA_TICK=1 keeps the old way (only the tick).
bool LegacyAreaTick() {
    static const bool legacy = [] {
        const char* env = std::getenv("TLG_LEGACY_AREA_TICK");
        return env != nullptr && env[0] == '1';
    }();
    return legacy;
}

// The game's return values are passed on; an error of the settings is logged once, like the tick's.
constexpr std::string_view AreaWriteWrap = R"(
do local ls,u=loadstring or load,unpack or table.unpack
local function A() if not _TLGAREA then return end local ok,e=pcall(_TLGAREA)
if not ok and e~=_TLGERR then _TLGERR=e local g=ls('--TLGLOG error: '..tostring(e)) if g then g() end end end
local function P(...) return {n=select('#',...),...} end
local w=0
local function W(n) local o=SetGI and SetGI[n] if type(o)=='function' then w=w+1
SetGI[n]=function(...) local r=P(o(...)) A() return u(r,1,r.n) end end end
W('SetEnv') W('SetLight') W('onCut') W('onEvent_Delay')
if w~=4 then local g=ls('--TLGLOG error: area settings wrap found '..w..' of 4 game functions') if g then g() end end end
)";

constexpr std::string_view Bootstrap = R"(
do local n,ls,run=0,loadstring or load RegisterTick(function() n=n+1 if n>=15 then n=0
local f,e=ls(run and '--TLGSET' or '--TLGSET new') local ok=true
if f then ok,e=pcall(f) if ok and type(e)=='function' then run=e end end
if f and ok and run then ok,e=pcall(run) end
if (not f or not ok) and e~=_TLGERR then _TLGERR=e local g=ls('--TLGLOG error: '..tostring(e)) if g then g() end end
end end) end
)";

// Shared by every TLGSET chunk: Scale keeps the game's own value per object property and
// writes it times pct/100, or plus add when given (vectors: the listed components; set: fixed
// values for some of them, e.g. {-1} for the first). A value differing from our last write was
// set by the game (cutscene, area change): it becomes the new base. Feature turns a
// pass off at 0% (it costs nothing then) and back on when the game had it.
constexpr std::string_view Prelude = R"(
local ls=loadstring or load
local function L(s) local f=ls('--TLGLOG '..s) if f then f() end end
_TLGB=_TLGB or {}
local B=_TLGB
local function Parts(v) local t={} for n in tostring(v):gmatch('%S+') do t[#t+1]=tonumber(n) or 0 end return t end
local function Scale(o,key,prop,pct,parts,add,set)
  if not o then return end
  local cur=o[prop]
  local s=tostring(cur)
  local e=B[key]
  if not e or s~=e.w then e={b=parts and Parts(cur) or cur} B[key]=e end
  if parts then
    if type(cur)~='userdata' then return end
    local t={} for i=1,4 do t[i]=e.b[i] or 0 end
    for _,i in ipairs(parts) do t[i]=add and t[i]+add or t[i]*pct/100 end
    if set then for i,x in pairs(set) do t[i]=x end end
    local n=Vector(t[1],t[2],t[3],t[4])
    if tostring(n)~=s then o[prop]=n end
  else
    if type(cur)~='number' then return end
    local w=add and e.b+add or e.b*pct/100
    if w~=cur then o[prop]=w end
  end
  e.w=tostring(o[prop])
end
B.off=B.off or {}
local function Feature(o,name,pct)
  if not o or type(o.features)~='string' then return end
  local on=o.features:find(name,1,true)~=nil
  if pct==0 and on then o.features='~'..name B.off[name]=true
  elseif pct>0 and B.off[name] then B.off[name]=nil if not on then o.features='|'..name end end
end
local X,XY,XZ,ALL,XYZ={1},{1,2},{1,3},{1,2,3,4},{1,2,3}
local function Loading() return RegionController.IsLoading() end
-- Names of the objects of one class whose name contains match; the class of each name is looked
-- up once. EnumerateObjectList(match) filters in the engine (a substring test on the name): the
-- full list is ~200k names, and pushing those into Lua after every load stalled the game 0.7-0.9 s.
local function Each(key,class,match)
  local l=B[key] or {c={}}
  B[key]=l
  if not l.n or l.gen~=B.gen then
    l.n={} l.gen=B.gen
    local all=EnumerateObjectList(match) or {}
    for _,n in ipairs(all) do
      local c=l.c[n]
      if c==nil then
        local o=FindObject(n)
        if o then c=tostring(o._class_name)==class l.c[n]=c end
      end
      if c then l.n[#l.n+1]=n end
    end
  end
  return l.n
end
-- The wind settings write once per area load and when the user changes them, not every run (a
-- value the game resets in between returns at the next load).
local function Due(key,v)
  local e=B[key]
  if type(e)=='table' and e.g==B.gen and e.v==v then return false end
  B[key]={g=B.gen,v=v} return true
end
-- Trico's feathers and hair sway by the wind Influence of his SwingTypes (one per model part).
-- At the default nothing runs once restored.
local INF={'InfluencePlusMin','InfluencePlusMax','InfluenceMinusMin','InfluenceMinusMax'}
local function Feathers(pct)
  if pct==100 and not B.swd or not Due('swa',pct) then return end
  for _,n in ipairs(Each('swl','SwingType','chara/skin/condor')) do
    local o=FindObject(n)
    for _,k in ipairs(INF) do Scale(o,'sw|'..n..'|'..k,k,pct,XYZ) end
  end
  B.swd=pct~=100
end
-- Trico's coat: the x and y of furScale on his FurTypes (one per model part) set its length.
-- At the default nothing runs once restored.
local function Fur(pct)
  if pct==100 and not B.fud or not Due('fua',pct) then return end
  for _,n in ipairs(Each('ful','FurType','_fur')) do
    Scale(FindObject(n),'fu|'..n,'furScale',pct,XY)
  end
  B.fud=pct~=100
end
-- Trico's drool (tlg.ini trico_drool): the game's own drool code (Ai2.Condor.Slaver,
-- condorcommonslaver.lua) stops before it shows the drool ("we were asked to remove the drool for
-- now"). While the setting is on, its step is ours: 1 = always thick, 2 = the developers' plan
-- (thickens while Trico wants a smell pot or the boy's smell bottle, thins and hides after).
-- A stage load brings the game's step back; the next run replaces it again. 0 = the game's own.
local function Drool(m)
  local S=Ai2 and Ai2.Condor and Ai2.Condor.Slaver
  if not S or type(S.ControlAlphaThreshold)~='function' then return end
  local D=_TLGDR or {} _TLGDR=D
  local was=D.m D.m=m
  if m==0 and not D.f then return end
  if S.ControlAlphaThreshold~=D.f then
    D.orig=S.ControlAlphaThreshold
    D.f=function(self,props)
      local mode=_TLGDR.m
      if mode==0 then return _TLGDR.orig(self,props) end
      local p=props.currentInfo.work.SlaverParam
      if not p.smCondorSlaver or not p.sknMeshSlaver then self:OnInitWork(props) end
      local mat,mesh=p.smCondorSlaver,p.sknMeshSlaver
      if not mat or not mesh then return end
      local a=self.fConstAlphaThresholdMin
      if mode==2 then
        a=mat.alphaThreshold+(self:IsIntrTargetSlavableObj(props) and -1 or 1)*props.currentInfo.dt*self.fConstChangeSpeed
        a=Ai2.Utils.Clamp(a,self.fConstAlphaThresholdMin,self.fConstAlphaThresholdMax)
      end
      if a~=mat.alphaThreshold then mat.alphaThreshold=a end
      local hide=a>1
      if (tostring(mesh.renderableFlags):find('Hidden',1,true)~=nil)~=hide then
        mesh.renderableFlags=hide and '|Hidden' or '~Hidden'
      end
    end
    S.ControlAlphaThreshold=D.f
  end
  -- The extra Tricos share the drool material: theirs shows whenever the story Trico's does.
  local mat=FindObject('game/materials/SM_condor_slaver_01')
  local hide=m==0 or not mat or mat.alphaThreshold>1
  if m==0 and was and was~=0 then
    if mat then mat.alphaThreshold=S.fConstAlphaThresholdMax or 1.02 end
    local o=MS.SearchObject('F:Condor|A:cdrA_slaver')
    local mesh=o and FindExtensionByType(o,'SkinMesh')
    if mesh then mesh.renderableFlags='|Hidden' end
  end
  if m==0 and (not was or was==0) then return end
  for i=0,7 do
    local name=string.format('Condor%02d',i)
    if FindObject(name) then
      local o=MS.SearchObject('F:'..name..'|A:cdrA_slaver')
      local mesh=o and FindExtensionByType(o,'SkinMesh')
      if mesh and (tostring(mesh.renderableFlags):find('Hidden',1,true)~=nil)~=hide then
        mesh.renderableFlags=hide and '|Hidden' or '~Hidden'
      end
    end
  end
end
-- Mods > Trico plays (tlg.ini mod_plays, default on): the game's own "Play" act in his boy-interest
-- table (intactprobabilitycondor_player.lua Player_Play: sniff the boy, then paw him left, right or
-- with the claws) has ValidCnd "return false -- sealed for now". On: it may run under the same check
-- as his cheek rubs (ActHierarchy_CheekActCheck: boy clear of ledges, not on a ladder, within 4 m
-- height). Re-applied every run (a stage load rebuilds
-- the table); off puts the game's own condition back.
local function Plays(on)
  local P=Ai2 and Ai2.IntActProbability and Ai2.IntActProbability.Condor
  P=P and P.Player_Play
  if not P or type(P.tbl)~='table' or type(ActHierarchy_CheekActCheck)~='function' then return end
  local D=_TLGPL or {} _TLGPL=D
  for _,e in ipairs(P.tbl) do
    if e.name=='Play' then
      if e.ValidCnd~=ActHierarchy_CheekActCheck then D.orig=e.ValidCnd end
      local want=on and ActHierarchy_CheekActCheck or D.orig
      if want and e.ValidCnd~=want then e.ValidCnd=want end
    end
  end
end
-- Mods > Trico throws up (tlg.ini mod_throw_up): AddSpitOutIntr (condorcommonactioneatable.lua),
-- called when his stomach is full of barrels, only skips the act ("sealed by order 20160704,
-- briefly back, sealed again 20160726"). 1 = run the developers' commented-out block instead (the
-- same one the Throw up trick runs); the act's own marker events then empty his stomach.
-- 0 = the game's own (skip). Any error falls back to the game's own.
local function ThrowUp(m)
  local C=Ai2 and Ai2.CommonScript and Ai2.CommonScript.Condor
  if not C or type(C.AddSpitOutIntr)~='function' then return end
  local D=_TLGTU or {} _TLGTU=D D.m=m
  if m==0 and not D.f then return end
  if C.AddSpitOutIntr~=D.f then
    D.orig=C.AddSpitOutIntr
    D.f=function(props)
      if _TLGTU.m==0 then return _TLGTU.orig(props) end
      local ok,e=pcall(function()
        local work=props.currentInfo.work
        if not work.LoadSpitOutIntr then work.LoadSpitOutIntr=Load('game/ai/condor_interest/SpitOut_intr') end
        local intr=work.LoadSpitOutIntr Connect('_world',intr)
        SetWorldPosition(intr,tostring(FindObject('game/ai/condor_interest/Idling_locater').worldPosition))
        Ai2.CommonScript.Condor.AddIntrList(props,intr._object_name)
        Ai2.CommonScript.Condor.ControlGazeLevel(props,intr._object_name,'SubSpitOutIntr','subMax')
        L('mod throw up: natural')
      end)
      if not ok then L('mod throw up error: '..tostring(e)) return _TLGTU.orig(props) end
    end
    C.AddSpitOutIntr=D.f
  end
end
-- Mods > All treasures (tlg.ini mod_treasures): the developers' Treasure.DbgFullOpen() owns every
-- treasure; the Treasures entry of the options menu only shows after a finished run (lap 2). Both
-- are written to the save (SavePerpetual), so they stay after the setting is turned off.
local function Treasures(on)
  if not on or _TLGTRS or type(Treasure)~='table' or type(Treasure.DbgFullOpen)~='function' then return end
  local sd=FindObject('_savedata') local pd=sd and sd.perpetualData
  if not pd then return end
  _TLGTRS=true
  Treasure.DbgFullOpen()
  if (pd.lap or 1)<2 then pd.lap=2 end
  if (pd.treasurePoint or 0)<999 then pd.treasurePoint=999 end
  if SavePerpetual then SavePerpetual() end
end
-- Button icons: Xbox (issue #61). The game draws every button hint from one picture of the pad and
-- puts a glow on the button to press, at the places in GuideSystem._Const.BUTTON. The picture is
-- swapped on the PC side (vk_texture_pack.cpp); here the glow moves to the same button on our Xbox
-- drawing (table from scripts/make_xbox_pad.py), and the hints are rebuilt with the game's own
-- RegenerationGuide so they pick the new places up. Idea from SulphurS16/TLG-Port (pc_prompts).
local XBOXPAD={R1={158.0,7.7},R2={159.4,-1.1},L1={66.0,7.7},L2={64.6,-1.1},Left={82.1,56.9},
  Right={99.6,56.9},Up={90.8,48.2},Down={90.8,65.6},Square={142.4,33.0},Cross={152.5,43.1},
  Circle={162.6,33.0},Triangle={152.5,22.9},StickBaseL={71.5,33.0},StickBaseR={133.2,56.9},
  Push={100.0,33.0},PS={112.0,21.0},Select={100.0,33.0},Start={124.0,33.0}}
-- wide: screen shape / 16:9 (1 up to 16:9). The game draws the glow that much wider, from its left
-- edge (the glow sheet has 32 pixels a button), so its place moves left by half the extra width.
-- The PlayStation places get the same move under names of their own ('Ps'..name), wider than 16:9.
-- mode: 0 PlayStation, 1 Xbox, 2 keyboard and mouse (issue #136). ver changes with every key or
-- pad remap (tlg_keycaps.cpp); remap: the button each hint button glows on with a remapped pad
-- ({Cross='Circle'}: the controller's cross is bound to circle, so the glow goes on circle).
-- Keyboard: every hint gets a picture of its own with just its keys (a slot texture tlg_guide_NN,
-- drawn on the PC side) instead of the pad, and its glow goes on those keys ('K'..slot..name).
local function ButtonIcons(mode,wide,ver,remap)
  local G=GuideSystem local B=G and G._Const and G._Const.BUTTON
  if not B or not B.Cross or Loading() then return end
  if not Guide_SetButtonData or not Guide_SetButtonParam or not Guide_CreateGuide then return end
  -- The engine keeps the first place it was given for a button name, so the other places go in
  -- under names of their own ('Xb'..name and so on, tagged per remap and screen shape) and the
  -- hints ask for those.
  local shift=16*((wide or 1)-1)
  remap=remap or {}
  local tag=tostring(ver or 0)..string.format('_%d_',math.floor(shift*10+0.5))
  _TLGPADTAG=tag _TLGPADXB=mode==1 _TLGPADKB=mode==2
  _TLGPADPS=shift>0.05 or next(remap)~=nil
  local function Keys()
    _TLGKB={}
    if not _TLGPADKB or not G.data_list then return end
    _TLGKBTEX=_TLGKBTEX or {}
    local ls=loadstring or load
    for i,data in ipairs(G.data_list) do
      local p=data.sysParam local e=data.effect and data.effect.Param
      if p and p.DbgName and e then
        local seen,list={},{}
        for j,ef in pairs(e) do local id=ef.uvID
          if type(id)=='string' and not seen[id] then seen[id]=true list[#list+1]=id end
        end
        table.sort(list)
        local f=#list>0 and ls('--TLGKBM '..table.concat(list,'+'))
        local slot,glow if f then slot,glow=f() end
        if slot then
          local tex=_TLGKBTEX[slot]
          if tex==nil then
            local ok,t=pcall(Load,string.format('game/textures/ui/alert/tlg_guide_%02d',slot))
            tex=ok and t or false _TLGKBTEX[slot]=tex
          end
          local ok,name=false,nil
          if tex then ok,name=pcall(tex.GetName,tex) end
          if ok and name then
            local ids={}
            for id,g in pairs(glow) do local d=B[g[3] and 'StickBaseL' or 'Square']
              Guide_SetButtonData('K'..tag..slot..id,d.uv[1],d.uv[2],d.uv[3],d.uv[4],g[1]-shift,g[2]) ids[id]=true
            end
            _TLGKB[p.DbgName]={slot=slot,tex=name,ids=ids}
          end
        end
      end
    end
  end
  local function Names()
    for k,d in pairs(B) do
      if d.uv and d.offsetX then
        local q=B[remap[k] or k] and (remap[k] or k) or k local o=B[q]
        local x=XBOXPAD[q]
        if x then Guide_SetButtonData('Xb'..tag..k,o.uv[1],o.uv[2],o.uv[3],o.uv[4],x[1]-shift,x[2]) end
        if _TLGPADPS then Guide_SetButtonData('Ps'..tag..k,o.uv[1],o.uv[2],o.uv[3],o.uv[4],o.offsetX-shift,o.offsetY) end
      end
    end
    Keys()
  end
  if not _TLGPADSET then
    _TLGPADSET=Guide_SetButtonParam
    Guide_SetButtonParam=function(n,id,...)
      if type(id)=='string' then
        local k=_TLGPADKB and _TLGKB and _TLGKB[n]
        if k then if k.ids[id] then id='K'.._TLGPADTAG..k.slot..id end
        elseif _TLGPADXB and XBOXPAD[id] then id='Xb'.._TLGPADTAG..id
        elseif _TLGPADPS and B[id] then id='Ps'.._TLGPADTAG..id end
      end
      return _TLGPADSET(n,id,...)
    end
  end
  if not _TLGGUIDESET then
    -- The 10th value is the pad picture: a hint with keys gets its slot picture instead.
    _TLGGUIDESET=Guide_CreateGuide
    Guide_CreateGuide=function(n,a2,a3,a4,a5,a6,a7,a8,a9,a10,...)
      local k=_TLGPADKB and _TLGKB and _TLGKB[n]
      if k then a10=k.tex end
      return _TLGGUIDESET(n,a2,a3,a4,a5,a6,a7,a8,a9,a10,...)
    end
  end
  if not G._tlgCreate then
    G._tlgCreate=G.CreateObject
    G.CreateObject=function(self,...) pcall(Names) return G._tlgCreate(self,...) end
  end
  -- The first run regenerates too when the PlayStation places move (hints made before the hook).
  local state=mode..'|'..tag
  if _TLGPADSTATE==state then return end
  local first=_TLGPADSTATE==nil
  _TLGPADSTATE=state
  if first and mode==0 and not _TLGPADPS then return end
  if G.isCreateObj then pcall(G.RegenerationGuide,G) end
end

-- Mods > ICO horns (tlg.ini mod_horns 1): the boy wears horns on his head bone, a nod to Ico. Own
-- models (bone white, black tip) from the horn archive the launcher builds; without that archive
-- the load fails and nothing shows (tried again after the next stage load). A stage load removes
-- them and the next run puts them back. The hair around each root is a part of its own (icohair, from the
-- same archive; an older archive has none, then only the horns show). Height 0.08: the horns come out
-- through the headband, like Ico's (picked live 2026-12-27; was 0.09).
local ICOHORN='game/assets/props/level/icohorn_%sx/icohorn_%sx'
local ICOHAIR='game/assets/props/level/icohair_%sx/icohair_%sx'
local function Has(n) local ok,v=pcall(function() return Exists(FindObject(n)) end) return ok and v end
local function Horns(on)
  local H=_TLGHORN
  if H and (not on or not Has(H[1]) or not Has(H[2])) then
    for _,n in ipairs(H) do
      if Has(n) then local o=FindObject(n) pcall(Disconnect,o) o.entityFlags='|Hide' end
    end
    H=nil _TLGHORN=nil
  end
  if not Has('Player') then _TLGHORNX=nil return end
  if not on or H or _TLGHORNX then return end
  local ok,head=pcall(GameCharacter.FindBone,'Player','jt_Head')
  if not ok or not head then return end
  H={}
  for _,side in ipairs({'r','l'}) do
    for i,path in ipairs({ICOHORN,ICOHAIR}) do
      local got,o=pcall(Load,path:format(side,side))
      local c=got and o and (FindObject(o) or o)
      if not c and i==1 then _TLGHORNX=true return end
      if c then
        Connect(head,c)
        c.entityFlags='~Hide'
        c.rotation='90 90 0'
        c.scale='1 1 1 1'
        c.position='0.08 -0.03 0 1'
        H[#H+1]=c:GetName()
      end
    end
  end
  _TLGHORN=H
end
-- Mods > Foxtail toy (tlg.ini mod_foxtail 1): the boy holds the cut foxtail toy in his right hand
-- (own model, from the same archive as the horns). _TLGFOXWANT says who wants it: 'keep' (the
-- Foxtail button) or 'play' (Play like a cat, for the move only). The game's Hide flag does not hide
-- it once it hangs on the hand bone, so it is hidden by scale 0 (live 2026-11-23). Shown at 1.5x
-- (the size picked live). A stage load removes it; the next run puts it back while it is wanted.
local FOXTAIL='game/assets/props/level/foxtail_toy/foxtail_toy'
function _TLGFox(show)
  local n=_TLGFOXO
  if n and not Has(n) then n=nil _TLGFOXO=nil _TLGFOXSHOWN=nil end
  if not show then
    if n and _TLGFOXSHOWN then pcall(function() FindObject(n).scale='0 0 0 1' end) end
    _TLGFOXSHOWN=nil return true
  end
  if not n then
    if _TLGFOXX or not Has('Player') then return false end
    local ok,hand=pcall(GameCharacter.FindBone,'Player','jt_Item_inHand_Rt')
    if not ok or not hand then return false end
    local got,o=pcall(Load,FOXTAIL)
    local c=got and o and (FindObject(o) or o)
    if not c then _TLGFOXX=true L('fun foxtail: model missing (build it in the launcher)') return false end
    Connect(hand,c) c.position='0 0 0 1' c.rotation='0 0 0'
    n=c:GetName() _TLGFOXO=n
  end
  if not _TLGFOXSHOWN then
    local ok=pcall(function() local c=FindObject(n) c.entityFlags='~Hide' c.scale='1.5 1.5 1.5 1' end)
    _TLGFOXSHOWN=ok or nil
  end
  return true
end
local function Foxtail(on)
  if not on then _TLGFOXWANT=nil end
  if not Has('Player') then _TLGFOXX=nil end
  _TLGFOXON=on
  _TLGFox(on and _TLGFOXWANT~=nil)
end
-- Boy's look (tlg.ini boy_look): 0 = the boy himself, 1..11 = one of the village children of the
-- cutscenes (game/assets/event/common/skin/childa/child<a..k>_model, in trico_boot and trico_003).
-- The children are built on the boy's own skeleton (same bone names, same size), so a copy put on
-- Player follows every move of his. His own skin meshes are hidden (NoRender) again on every run,
-- as the game may show them again. Horns and the foxtail toy hang on his bones and stay. A stage
-- load drops the copy; the next run makes a new one. Live test 2026-12-14 (Garden Terrace).
local LOOKS='abcdefghijk'
local function LookShow(n,on)
  pcall(VisitExtensionByType,n,'SkinMesh',function(r) r.renderableFlags=on and '~NoRender' or '|NoRender' end,true)
end
local function BoyRoot(pl,mine)
  local ok,ch=pcall(function() return pl.children end)
  if not ok or not ch then return end
  local first
  for i=1,ch._size do
    local n=ch[i]._object_name
    if n~=mine then
      local k=0
      pcall(VisitExtensionByType,n,'SkinMesh',function() k=k+1 end,true)
      if k>0 then
        if string.find(n,'boyA_model',1,true) then return n end
        first=first or n
      end
    end
  end
  return first
end
local function BoyLook(m)
  local W=_TLGLOOK
  local pl=Has('Player') and FindObject('Player')
  if W and (W.m~=m or not pl or not Has(W.c) or not Has(W.b)) then
    if Has(W.c) then
      LookShow(W.c,false)
      pcall(function() local o=FindObject(W.c) Disconnect(o) o.entityFlags='|Hide' end)
    end
    if Has(W.b) then LookShow(W.b,true) end
    W=nil _TLGLOOK=nil
  end
  if not pl then _TLGLOOKX=nil return end
  if m<1 or m>#LOOKS then return end
  if not W then
    if _TLGLOOKX==m then return end
    local b=BoyRoot(pl)
    if not b then return end
    local k=LOOKS:sub(m,m)
    local fn='game/assets/event/common/skin/childa/child'..k..'_model'
    -- Clone gives the new object's name (a string).
    local ok,c=pcall(function() return Clone(FindObject(fn) or Load(fn)) end)
    local name=ok and type(c)=='string' and c or nil
    if not name or not Has(name) then _TLGLOOKX=m L('fun boy look: child'..k..' did not load') return end
    Connect(pl,c)
    pcall(VisitExtensionByType,c,'SkinMesh',function(r) r.decalId='Boy' end,true)
    W={m=m,c=name,b=b} _TLGLOOK=W
    L('fun boy look: child'..k..' on '..b)
  end
  LookShow(W.b,false)
end
-- The boy's tattoos (tlg.ini boy_tattoos): 0 = as in the story, 1 none, 2 full, 3 full and glowing,
-- 4 faded.
-- They live on his skin material SM_boya_skin_04; his clothes have their own materials, so they stay
-- as they are. None uses the game's own switch from the s19 flashback (BoyNoTattooOn/Off):
-- alphaThreshold 0 hides the tattoos, 1 shows them. The tattoo level runs 0..7 and the marks thin out
-- as it rises: full holds level 0, as at the start, and faded level 7, through the game's own
-- TatooLevel.Override event, which leaves the save alone (the s18 credits and s19 use it);
-- Override.end goes back to the save's level. The engine keeps level*0.05 in refractionAmount, and
-- both are checked again every 30 runs, as a stage may set its own. The glow is the curse glow of
-- common/tatoostate.lua at its peak, held steady; while the game runs that glow itself
-- (Tatoo_State.b_tatu>0) it is left alone, and its fade ends on the game's off values.
local TATSKIN='game/materials/SM_boya_skin_04'
local function TatGlow(s,on)
  pcall(function()
    s.color2=on and '52 111 89 255 0.25' or '52 111 89 255 0'
    s.customParamArray[2]=on and '0.4, 1.25, 0, 0.03' or '0.4, 0, 0, 0.03'
  end)
end
local function TatHide(s,on) pcall(function() s.alphaThreshold=on and 0 or 1 end) end
local function Tattoos(m)
  local T=_TLGTAT or {} _TLGTAT=T
  if m==0 and not T.o and not T.g and not T.h then return end
  local s=FindObject(TATSKIN)
  if not s or not Exists(s) then T.m=nil return end
  local ts=Tatoo_State
  local busy=type(ts)=='table' and (tonumber(ts.b_tatu) or 0)>0
  local new=T.m~=m or T.gen~=B.gen
  if m~=1 and T.h then TatHide(s,false) T.h=nil end
  if m~=3 and T.g and not busy then TatGlow(s,false) T.g=nil end
  if m<2 and T.o then PostEvent('TatooLevel.Override.end','','') T.o=nil end
  if m==0 then
    if T.m and T.m~=0 then L('fun tattoos: as in the story') end
    T.m=nil return
  end
  T.n=(T.n or 0)+1
  if not new and T.n<30 then return end
  T.n=0
  if m==1 then
    local ok,a=pcall(function() return tonumber(s.alphaThreshold) end)
    if new or not ok or a~=0 then TatHide(s,true) end
    T.h=true
    if T.m~=m then L('fun tattoos: none') end
  else
    local want=m==4 and 7 or 0
    local ok,lv=pcall(function() return tonumber(s.refractionAmount) end)
    if new or not ok or not lv or math.abs(lv-want*0.05)>0.01 then
      PostEvent('TatooLevel.Override.start','',tostring(want))
      T.o=true
    end
    if m==3 and not busy then TatGlow(s,true) T.g=true end
    if T.m~=m then L('fun tattoos: '..(m==4 and 'faded' or 'full')..(m==3 and ', glowing' or '')) end
  end
  T.m=m T.gen=B.gen
end
-- Trico's helmet (tlg.ini trico_helmet): 0 = the story's own, 1 armour helmet, 2 broken helmet,
-- 3 the other Trico's mask, 4 none. The game sets Trico's look ~30 times along the story
-- (CharacterMngr.SetupTricoParts -> CondorCharacter.SetParts); our wrapper swaps the helmet part
-- for our Trico only (other Tricos keep theirs) and remembers the story's choice for mode 0.
-- Applied once on a change or a new Trico; a stage load that brings the game's SetParts back is
-- wrapped again on the next run.
local HELMETS={'TricoHelmet','TricoHelmetBroken','AricoHelmet','DisableHelmet'}
local function Helmet(m)
  local C,P=CondorCharacter,GCharacterParam
  if not C or type(C.SetParts)~='function' or not P or not CharacterMngr then return end
  local H=_TLGHELM or {} _TLGHELM=H
  if m==0 and not H.f then return end
  H.want=HELMETS[m] and P[HELMETS[m]] or nil
  if C.SetParts~=H.f then
    H.orig=C.SetParts
    H.f=function(self,data)
      local W=_TLGHELM
      if type(data)=='table' then
        local ok,t=pcall(CharacterMngr.GetTrico,CharacterMngr)
        if ok and self==t then
          if data.helmet then W.story=data.helmet end
          if W.want then
            local c={} for k,v in pairs(data) do c[k]=v end c.helmet=W.want data=c
          end
        end
      end
      return W.orig(self,data)
    end
    C.SetParts=H.f
  end
  local ok,t=pcall(CharacterMngr.GetTrico,CharacterMngr)
  if not ok or not t then H.t=nil return end
  if H.t==t and H.m==m then return end
  -- SetPartsFunc.helmet hides the helmet named in PartsSettings.Current, so Current must follow
  -- each swap (a copy with the new helmet), or the next swap leaves the old model on (11-23).
  -- Not SetParts with only the helmet: that makes Current helmet-only and breaks later tail swaps.
  local set=C.SetPartsFunc and C.SetPartsFunc.helmet
  local ps=t.PartsSettings
  if type(set)~='function' or type(ps)~='table' or type(ps.Current)~='table' then return end
  local part=H.want or H.story or P.DisableHelmet
  if part and pcall(set,t,part) then
    local n={} for k,v in pairs(ps.Current) do n[k]=v end n.helmet=part ps.Current=n
    H.t=t H.m=m
  end
end
-- Field of view: every camera mode has its own GameCameraParam (Base_FovDeg 70 as shipped).
-- gamecamera_param_ref is the live camera the game blends toward the current mode each frame:
-- widening it too fed our own result back into the blend and the view grew on and on (#119).
-- The game also copies widened params (the cutscene param at the title screen): a value we wrote
-- keeps the game's value it came from (W), so a copy is not widened a second time.
-- fresh: the game has just written its own value (OverwriteParam), it is the new base.
local function FovOne(o,n,pct,fresh)
  local W=B.fovw or {} B.fovw=W
  local key='fov|'..n
  local s,e=tostring(o.Base_FovDeg),B[key]
  if fresh then B[key]={b=o.Base_FovDeg,w=s}
  elseif W[s] and (not e or s~=e.w) then B[key]={b=W[s],w=s} end
  Scale(o,key,'Base_FovDeg',pct)
  if B[key] then W[tostring(o.Base_FovDeg)]=B[key].b end
end
-- The game makes camera params on the spot (a lever, Trico's jump: a clone filled from its tables
-- by GameCamera.OverwriteParam); they are not in the list made at the area load, so the wrap
-- widens each one right after the game fills it.
local function FovWrap()
  local G=GameCamera
  if type(G)~='table' or type(G.OverwriteParam)~='function' or G.OverwriteParam==B.fovwf then return end
  local orig=G.OverwriteParam
  B.fovwf=function(modified,obj,...)
    if type(obj)=='string' then obj=FindObject(obj) end
    local before=obj and obj.Base_FovDeg
    local r=orig(modified,obj,...)
    local pct=B.fovpct
    if obj and pct and pct~=100 and type(obj.Base_FovDeg)=='number' then
      local ok,n=pcall(function() return obj:GetName() end)
      if ok and type(n)=='string' and n~='gamecamera_param_ref' then
        FovOne(obj,n,pct,obj.Base_FovDeg~=before)
        B.fovc=(B.fovc or 0)+1
      end
    end
    return r
  end
  G.OverwriteParam=B.fovwf
end
local function Fov(deg)
  if deg==70 and not B.fovd then return end
  local pct=deg*100/70
  B.fovpct=pct
  FovWrap()
  for _,n in ipairs(Each('fovl','GameCameraParam','gamecamera_param')) do
    local o=FindObject(n)
    if o and n~='gamecamera_param_ref' then FovOne(o,n,pct) end
  end
  B.fovd=deg~=70
end
-- Grass: the instanced grass ships with skipFrame/slowFrame 4 (animates every 4th frame); on
-- sets 1 on every GrassType, off restores the game's values.
local GRF={'skipFrame','slowFrame'}
local function Grass(on)
  if not on and not B.grd or not Due('gra',on) then return end
  for _,n in ipairs(Each('grl','GrassType','grass')) do
    local o=FindObject(n)
    for _,k in ipairs(GRF) do
      local key='gr|'..n..'|'..k
      if o and type(o[k])=='number' then
        if B[key]==nil then B[key]=o[k] end
        local w=on and 1 or B[key]
        if o[k]~=w then o[k]=w end
      end
    end
  end
  B.grd=on
end
-- Wind: the boy's receiver (WindRecvExt2311_SNt001*, hair and clothing) caps the scene wind by
-- MaxStrength; tree and leaf motion is VertexClusterParam.windIntensity (the boy's hair param
-- SNt006 excluded). Percent of the game's value.
local function BoyWind(pct)
  if pct==100 and not B.bwd or not Due('bwa',pct) then return end
  for _,n in ipairs(Each('bwl','WindRecvExt','2311_SNt001')) do
    Scale(FindObject(n),'bw|'..n,'MaxStrength',pct)
  end
  B.bwd=pct~=100
end
local function TreeWind(pct)
  if pct==100 and not B.twd or not Due('twa',pct) then return end
  for _,n in ipairs(Each('twl','VertexClusterParam','VertexClusterParam')) do
    if not n:find('SNt006',1,true) then Scale(FindObject(n),'tw|'..n,'windIntensity',pct) end
  end
  B.twd=pct~=100
end
-- Brain room dome (s17_SentinelTower ST_010_BrainRoom, issue #100): BrainControlExt heals the dome
-- by darkDomeHealFastSpeed/SlowSpeed per frame, tuned for the PS4's 30 FPS, so at 120 FPS it grew
-- back 4x as fast. Scaled by the frame time to the 30 FPS pace (tested live 11-22: a quarter at
-- 120 FPS plays right); never above the game's own value, so 30 FPS and below stay as shipped.
-- darkDomeDamageSpeed, by which it shrinks under the boy's light, is added per frame as well (fork issue 89).
local DOME='F:game/stages/s17_SentinelTower/props/darkDome | EXT:BrainControlExt'
local function Dome()
  local okd,dt=pcall(MSC_GetGameDelta)
  if not okd or type(dt)~='number' or dt<=0 then return end
  B.domedt=(B.domedt or dt)*0.8+dt*0.2
  local oko,o=pcall(MS.SearchObject,DOME)
  if not oko or not o then return end
  local pct=math.min(100,B.domedt*3000)
  Scale(o,'domef','darkDomeHealFastSpeed',pct)
  Scale(o,'domes','darkDomeHealSlowSpeed',pct)
  Scale(o,'domed','darkDomeDamageSpeed',pct)
end
)";

// The start of the function the tick runs: objects are looked up again every run.
constexpr std::string_view PerRun = R"(
return function()
if _TLG_COLARM then pcall(_TLG_COLARM) end
if _TLGMISCHIEF and _TLG_TROPHYARM then pcall(_TLG_TROPHYARM) end
if _TLG_TRUST then pcall(_TLG_TRUST) end
B.run=(B.run or 0)+1
local pp=FindObject('_default_env_pp')
local cam=FindObject('_trico_camera')
local cs=FindObject('_default_env_cs')
-- Area loads add objects, so the lists above are made again when the game finishes a load
-- (RegionController.IsLoading goes back to false). Listing every object stalls the game, which
-- re-listing every 20 ticks did every few seconds with any wind setting off its default. Without
-- the loading state the lists are made again every 240 ticks.
local okl,ld=pcall(Loading)
B.gen=B.gen or 0
if not okl then if B.run%240==0 then B.gen=B.gen+1 end
elseif ld then B.ld=true elseif B.ld then B.ld=nil B.gen=B.gen+1 end
)";

// Development: the file named by TLG_LUA_EXEC runs once each time it changes (live console).
std::string DevChunk() {
    static const char* path = std::getenv("TLG_LUA_EXEC");
    static std::filesystem::file_time_type seen{};
    std::error_code error;
    if (!path) return {};
    const auto time = std::filesystem::last_write_time(path, error);
    if (error || time == seen) return {};
    seen = time;
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    std::printf("Lua: running %s\n", path);
    return "\ndo\nlocal pp,cam,cs=FindObject('_default_env_pp'),FindObject('_trico_camera'),"
           "FindObject('_default_env_cs')\n" +
           text.str() + "\nend\n";
}

// Extras tab commands (tlg_fun.h): queued by the menu, run once by the next tick, at the top of the
// settings chunk like DevChunk (the chunk differs, so it is sent and run; the next one is plain).
std::mutex fun_mutex;
std::string fun_queue;
std::atomic<int> fun_tricos{-1};
std::atomic<int> trust_level{0}; // Trico's trust (MischiefLua _TLG_TRUST), 0 = none or meter off
std::atomic<bool> disco{false}; // Trico's disco eyes (TlgFun::Disco)
std::atomic<bool> eye_custom{false}; // Trico's own eye colour (TlgFun::EyeColour)
std::string size_pending; // the latest Trico size, under fun_mutex: a slider drag sends only the last
std::atomic<float> trico_size{1.0f};
std::string cam_pending; // the latest free camera wish, under fun_mutex
std::atomic<bool> free_cam{false};
std::atomic<bool> photo{false};
std::atomic<bool> photo_frozen{true}; // photo mode: world frozen (Freeze world on / off button)
std::atomic<bool> photo_sticks_boy{false}; // photo mode: the sticks drive the boy, not the camera
std::atomic<uint32_t> photo_sticks{0x80808080u}; // the last raw sticks lx|ly<<8|rx<<16|ry<<24 (pad thread)
std::atomic<bool> pilot{false}; // Tricopilot (TlgFun::Tricopilot)
// Which camera watches him (TlgFun::PilotCam). Middle is what autoTrico() picks itself, so that
// stays our default; the launcher and the Extras tab can pick another one, also while he drives.
std::atomic<TlgFun::PilotCam> pilot_cam{[] {
    const char* env = std::getenv("TLG_TRICOPILOT_CAM");
    if (env && *env) {
        for (int i = 0; i < 4; ++i)
            if (std::string_view(env) == TlgFun::PilotCamKeys[i]) return TlgFun::PilotCam(i);
    }
    return TlgFun::PilotCam::Middle;
}()};
// Tricopilot for a whole run (TLG_TRICOPILOT=1, the launcher's benchmark): switched on as soon as a
// mission scene is entered, so it starts by itself after every load.
bool PilotWanted() {
    static const bool want = [] {
        const char* env = std::getenv("TLG_TRICOPILOT");
        return env && *env && std::string_view(env) != "0";
    }();
    return want;
}
std::string eye_pending; // the latest eye colour change, under fun_mutex: a picker drag sends only the last

void FunQueue(const std::string& code) {
    std::lock_guard lock(fun_mutex);
    fun_queue += "\ndo local ok,e=pcall(function()\n" + code + "\nend) if not ok then L('fun error: '..tostring(e)) end end\n";
}

// Column jump fix (workaround, issue #120): s14_CondorClash _000_Start, Trico's small slide turn
// on a column (c_column_turn_15_*) pushes his AI point away and back at ~146 m/s above 30 FPS, so
// the game warps him (proxy error rescue) or he freezes before the jump down. While he is on the
// last column (his chosen jump is Jump_column_to_stand, the jump down) and plays a slide turn (and
// 60 frames after) the frame rate is capped at 30, the same
// switch as the slow-motion fixes (no effect at 30 FPS). The Trico stage script does not load
// through tlg_lua_load and exists only in s14 (some time after the scene starts), so every settings
// tick (PerRun) looks for it and wraps its Exec once per script load ("column jump fix on").
constexpr std::string_view ColumnCapLua = R"(
_TLG_COLARM=function()
local T=Ai2 and Ai2.Condor and Ai2.Condor.StageScripts and Ai2.Condor.StageScripts.CondorClash
if T and not T._tlg_exec then
  T._tlg_exec=T.Exec
  local hold,on=0,false
  T.Exec=function(self,props)
    pcall(function()
      local i=props.currentInfo
      local s=i and i.selectSpAction
      local last=type(s)=='table' and s.name=='Jump_column_to_stand'
      if last and props.isColumnMovementMode and i.isPlayingSlideAnim then hold=60 elseif hold>0 then hold=hold-1 end
      local c=hold>0
      if c~=on then on=c L('column cap '..(c and 'on' or 'off')) end
    end)
    return T._tlg_exec(self,props)
  end
  L('column jump fix on')
end end
)";


// Beam slide turns (issue #120 on s14's last column, work issue 361 under s17's fans): standing on a beam, Trico's Stay
// action (ai2/actions/condor/staycondor.lua, Stay.Main) plans the next turn and writes its path into nearSlidePath, which the
// engine keeps locked while the previous slide animation still fades out (about 70-80 ms of game time). The plan comes a
// fixed few frames after that slide: later than the fade at 30 FPS, inside it at 60 and above, so the path reads back as
// (0,0,0) and the next slide pulls Trico along the beam to the world origin (s17: gone from under the fans after about
// 5 s, never climbs to the roof; s14: warped or frozen before the jump down). The rule of the author's lua_patches.json
// (StayCondor "local dstPos = goalPos": wait while the slide plays) at the call it guards: Stay.CalcTurnParam answers
// "Wait" (the game's own answer while its space checks are pending) as long as the slide group, fade included, still
// plays, so the plan is made on the first frame after it at any frame rate. No frame cap. At 30 FPS the plan mostly
// comes after the fade already (the wait is rare there). Where the author's rule is loaded it returns first and this never runs;
// this also covers his rule switched off (TLG_LUA_TIME=0, TLG_GAME_HOOKS=0) and game builds without his hook data.
// The settings tick (PerRun) wraps the method again whenever a script load replaced it ("slide turn wait on"); the first wait
// of each wrap and a wait over 600 checks (a slide that never ends) are log lines, _TLG_SLIDEWAITS / _TLG_SLIDEWAITMAX count
// the waits and the longest one (planner calls) for checks. The caller (Stay.Main) returns on "Wait" before it reads more.
// TLG_LEGACY_COLUMN_CAP=1: the old s14-only 30 FPS cap below instead (only when the author's rule is not loaded).
constexpr std::string_view SlideTurnLua = R"(
_TLG_COLARM=function()
local S=Ai2 and Ai2.Actions and Ai2.Actions.Condor and Ai2.Actions.Condor.Stay
if S and type(S.CalcTurnParam)=='function' and S.CalcTurnParam~=S._tlg_wait then
  local calc,said,run,long=S.CalcTurnParam,false,0,false
  S._tlg_wait=function(self,props,...)
    local i=type(props)=='table' and props.currentInfo
    if type(i)=='table' and i.isPlayingSlideAnim then
      run=run+1
      if not said then said=true L('slide turn waits for the slide to end') end
      if run==600 and not long then long=true L('slide turn wait: the slide still plays after 600 checks') end
      return 'Wait',nil,false
    end
    if run>0 then _TLG_SLIDEWAITS=(_TLG_SLIDEWAITS or 0)+1 _TLG_SLIDEWAITMAX=math.max(_TLG_SLIDEWAITMAX or 0,run) run=0 end
    return calc(self,props,...)
  end
  S.CalcTurnParam=S._tlg_wait
  L('slide turn wait on')
end end
)";

// Mods > Restored trophy (tlg.ini mod_mischief): the developers' cut trophy TROPHY_Set_on_Sleeping_Trico
// (ai2/condor/condorcommontrophy.lua, commented out with its two calls). Their own rule, run from the
// game's own trophy tick (Ai2.TrophyScript.Tick, condorscripttick.lua): while Trico sleeps or lies
// down, count the barrels, pots, helmets, shields and bolts inside his volume JudgeVol_Outer_Trophy24
// (still in his data, ai2volumeentitycondor.bod), less the one in the boy's hands; at least
// TrophySetupTbl.Set_on_Sleeping_Trico (3) for 3 s unlocks it. Their timer never started (nil), so
// it is ours here. The settings tick (PerRun) wraps the tick once per script load while it is on.
// "trophy mischief" goes to the C++ side, which unlocks the restored trophy (TlgTrophy::Mischief).
constexpr std::string_view MischiefLua = R"(
local MISCHIEF_SUB={'Barrel','Pot_Mini','TC_Barrel','TC_Barrel_pullOut','CA_Barrel','FF_Barrel','FB_Pot_Mini',
  'TreasurePot_Gold','TreasurePot_Silver','TreasurePot_Bronze','Pot_Bronz','Helmet','Mirror_Shield','Bolt'}
local function MischiefJudge(st)
  local U=Ai2.Utils
  local pp=U.GetAIProps('Player')
  local props=U.GetAIProps('Condor')
  if not pp or not props then return end
  local info=props.currentInfo
  local mode=info.controlMode
  local asleep=mode=='SLEEP' or mode=='LIEDOWN'
  local n=0
  if asleep then
    local ok,list=U.IsInVolumeSubTypeByAssetName(props,'JudgeVol_Outer_Trophy24',MISCHIEF_SUB)
    if ok and type(list)=='table' then
      for _ in pairs(list) do n=n+1 end
      local ext=pp.currentInfo and pp.currentInfo.ai2Ext
      local held=ext and ext.attachingInterestName
      if held and held~='' and U.IsInVolumeByAssetName(props,'JudgeVol_Outer_Trophy24',held) then n=n-1 end
    end
  end
  if asleep~=st.asleep or n~=st.n then
    st.asleep,st.n=asleep,n L('mischief '..tostring(mode)..' things '..n)
  end
  local need=(TrophySetupTbl and tonumber(TrophySetupTbl.Set_on_Sleeping_Trico)) or 3
  if n>=need then
    st.t=st.t+(tonumber(info.dt) or 0)
    if st.t>=3 and not st.done then st.done=true L('trophy mischief') end
  else st.t=0 end
end
_TLG_TROPHYARM=function()
  local T=Ai2 and Ai2.TrophyScript
  if not T or type(T.Tick)~='function' or T._tlg_tick then return end
  T._tlg_tick=T.Tick
  local st={t=0,n=-1}
  T.Tick=function(this,...)
    if _TLGMISCHIEF then
      local ok,err=pcall(MischiefJudge,st)
      if not ok and not st.err then st.err=true L('mischief error '..tostring(err)) end
    end
    return T._tlg_tick(this,...)
  end
  L('mischief judge on')
end
-- Mods > Trust meter (tlg.ini trust_meter): the game's own trust level (GetTrustLevel: one step per
-- stage, 1 to 16; 1 while Trico wears the other Trico's mask), sent when it changes; 0 = no Trico.
_TLG_TRUST=function()
  local lv=0
  if _TLGTRUSTON and Ai2 and Ai2.Utils and Ai2.Utils.GetAIProps('Condor') then
    local ok,v=pcall(Ai2.CommonScript.Condor.GetTrustLevel)
    lv=ok and tonumber(v) or 0
  end
  if lv~=_TLGTRUSTLV then _TLGTRUSTLV=lv L('trust '..lv) end
end
)";

// Grip log (TLG_GRIP_LOG=1, AMD fall-off test 2026-11-09): per tick the boy's physics state, what he
// rides or holds, his and Trico's position and the game's frame time. Quiet while nothing changes;
// at every state change it prints the last 2 s of ticks and the next 2 s, so a fall shows what
// Trico's body did under the boy right before it.
bool GripWanted() {
    static const bool want = [] {
        const char* env = std::getenv("TLG_GRIP_LOG");
        return env && *env && std::string_view(env) != "0";
    }();
    return want;
}
constexpr std::string_view GripLua = R"(
if _TLG_GRIP then pcall(UnRegisterTick,_TLG_GRIP) _TLG_GRIP=nil end
local ring,ri,post,last,tick,errs,lastsum={},0,0,nil,0,0,0
local lastanim,lastctx,pbl,pbs
local pb,pc,pp
local function V(o) if not o then return nil end local ok,p=pcall(function() return o.worldPosition or o.position end)
 if not ok or p==nil then return nil end local t={} for n in tostring(p):gmatch('[-%d%.e]+') do t[#t+1]=tonumber(n) end
 if #t<3 then return nil end return t end
local function F(x) return x and string.format('%.3f',x) or '-' end
local function Q(f,...) local ok,v=pcall(f,...) if ok then return v end return nil end
_TLG_GRIP=function()
 local ok,e=pcall(function()
  tick=tick+1
  local dt=Q(MSC_GetGameDelta)
  local st=tostring(Q(MS.BoyGetDynamicsState))
  local ride=Q(MS.BoyIsRidingOn,'Condor') local body=Q(MS.BoyIsRidingOn_OnlyBody,'Condor')
  local boy=Q(FindObject,'Player') local tr=Q(FindObject,'Condor') local sen=Q(FindObject,'Player_sensor-ext')
  local part,typ='-','-'
  local pe=sen and Q(function() return sen.TrackingPoint_Entity end)
  if sen then part=tostring(Q(function() return sen.TrackingPoint_CondorPartsAttribute end)) typ=tostring(Q(function() return sen.TrackingPoint_Type end)) end
  local b,c,pv=V(boy),V(tr),V(pe)
  local rel,bm,cm='-','-','-'
  if b and c then rel=F(b[1]-c[1])..','..F(b[2]-c[2])..','..F(b[3]-c[3]) end
  if b and pb then bm=F(math.sqrt((b[1]-pb[1])^2+(b[2]-pb[2])^2+(b[3]-pb[3])^2)) end
  if c and pc then cm=F(math.sqrt((c[1]-pc[1])^2+(c[2]-pc[2])^2+(c[3]-pc[3])^2)) end
  local prel,pm='-','-'
  if b and pv then prel=F(b[1]-pv[1])..','..F(b[2]-pv[2])..','..F(b[3]-pv[3]) end
  if pv and pp then pm=F(math.sqrt((pv[1]-pp[1])^2+(pv[2]-pp[2])^2+(pv[3]-pp[3])^2)) end
  pb,pc,pp=b,c,pv
  local anim=tostring(Q(function() return Ai2.Utils.GetAIProps('Condor').currentInfo.mainPlayingAnim end))
  local w=Q(function() return Ai2.Utils.GetAIProps('Condor').currentInfo.work end)
  local function VE(n) local o=Q(FindObject,n) if not o then return '-' end local f=tostring(Q(function() return o.Flags end)) return f:find('Disabled') and 'off' or 'ON' end
  local ux=tostring(Q(MS.BoyCompareStateUserdata,'isClimbRagdoll'))..'/'..tostring(Q(MS.BoyCompareStateUserdata,'isFall'))
  local ai=Q(function() return Ai2.Utils.GetAIProps('Condor').currentInfo.ai2Ext end)
  local bl=ai and V(Q(Ai2.Utils.FindBone,ai,'jt_LegUp_Lf')) local bs=ai and V(Q(Ai2.Utils.FindBone,ai,'jt_Spine'))
  local blm='-' if bl and pbl then blm=F(math.sqrt((bl[1]-pbl[1])^2+(bl[2]-pbl[2])^2+(bl[3]-pbl[3])^2)) end
  local bsm='-' if bs and pbs then bsm=F(math.sqrt((bs[1]-pbs[1])^2+(bs[2]-pbs[2])^2+(bs[3]-pbs[3])^2)) end
  local brel='-' if b and bl then brel=F(b[1]-bl[1])..','..F(b[2]-bl[2])..','..F(b[3]-bl[3]) end
  pbl,pbs=bl,bs
  local wd,wn='-','-'
  if ai and b then local best for _,n in ipairs({'jt_Wing_Shoulder_Lf','jt_Wing_ArmUp_Lf','jt_Wing_ArmLow_Lf','jt_Wing_Hand_Lf','jt_Wing_Fing_Lf','jt_Wing_Shoulder_Rt','jt_Wing_ArmUp_Rt','jt_Wing_ArmLow_Rt','jt_Wing_Hand_Rt','jt_Wing_Fing_Rt'}) do
   local p=V(Q(Ai2.Utils.FindBone,ai,n)) if p then local d=math.sqrt((b[1]-p[1])^2+(b[2]-p[2])^2+(b[3]-p[3])^2) if not best or d<best then best=d wn=n end end end
   if best then wd=F(best) end end
  local bones='legmove='..blm..' spinemove='..bsm..' boy-leg='..brel..' wing='..wn..'@'..wd
  local ctx='sb='..tostring(w and w.TC_ShockBallType)..'/'..tostring(w and w.TC_ShockBallOn)..' wing='..tostring(w and w.TC_WingVolFlag)..' deny='..VE('TC_B_bhv_deny_climb_01')..VE('TC_B_bhv_deny_climb_03')..' ffall='..VE('TC_B_bhv_climb_forcedFall_01')..' climbrag/fall='..ux..' care1='..tostring(w and w.TC_Care1_Clear)
  if ctx~=lastctx then L('grip ctx '..ctx..' boy='..st..' anim='..anim) lastctx=ctx end
  if anim~=lastanim then L('grip anim '..tostring(lastanim)..' -> '..anim..' boy='..st) lastanim=anim end
  local key=st..' ride='..tostring(ride)..' body='..tostring(body)..' part='..part..' type='..typ
  local clk=Q(os.clock) or 0
  local line=tick..' t='..F(clk)..' dt='..F(dt and dt*1000)..'ms '..key..' boy='..(b and F(b[1])..','..F(b[2])..','..F(b[3]) or '-')..' rel='..rel..' boymove='..bm..' tricomove='..cm..' partrel='..prel..' partmove='..pm..' anim='..anim..' '..ctx..' '..bones
  if key~=last then
   L('grip change '..tostring(last)..' -> '..key)
   for i=1,120 do local r=ring[(ri+i-1)%120+1] if r then L('grip pre '..r) end end
   ring={} ri=0 post=120 last=key
  end
  local near=ride or body or (b and c and math.abs(b[1]-c[1])+math.abs(b[2]-c[2])+math.abs(b[3]-c[3])<12)
  if post>0 or near then if post>0 then post=post-1 end L('grip '..line) else ri=ri%120+1 ring[ri]=line end
  if clk-lastsum>=1 then lastsum=clk L('grip sec '..line) end
 end)
 if not ok then errs=errs+1 if errs<5 then L('grip error: '..tostring(e)) end if errs>200 then UnRegisterTick(_TLG_GRIP) _TLG_GRIP=nil L('grip off: errors') end end
end
RegisterTick(_TLG_GRIP)
L('grip log armed')
)";
// Jog trap (fork issue 87: the boy jogs on the spot). Ten times a game second the boy's state is put
// into a 2 s ring; when a moving animation (B_move*, the emergency stance, a turn in place) goes on
// for 1.5 s while his place stays within 5 cm in normal play, the ring is written once to the log and
// to user/log/jog_trap.txt, at most every 10 s. The jog clip (B_stand_emergency_loop) has two users
// in the boy's graph (boy_bhv): the emergency stance, and the sideways and backward parts of the walk
// blend, which have no 'checkAngle' marker, so B_move cannot go back to B_stand while they lead.
// TLG_BOY_JOG_TRAP: 0 off, 1 on, test = any standing still counts (to see that it writes). Unset:
// on with TLG_NEW_ENGINE=1 or TLG_GRIP_LOG.
int JogTrapMode() { // 0 off, 1 on, 2 test
    static const int mode = [] {
        if (const char* env = std::getenv("TLG_BOY_JOG_TRAP"); env && *env) {
            return std::string_view(env) == "0" ? 0 : std::string_view(env) == "test" ? 2 : 1;
        }
        const char* engine = std::getenv("TLG_NEW_ENGINE");
        return (engine && *engine && std::string_view(engine) != "0") || GripWanted() ? 1 : 0;
    }();
    return mode;
}
constexpr std::string_view JogTrapLua = R"(
if _TLG_JOG then pcall(UnRegisterTick,_TLG_JOG) _TLG_JOG=nil end
local ring,n,acc,now,steps,last,still,errs={},0,0,0,0,-100,0,0
local function Q(f,...) local ok,v=pcall(f,...) if ok then return v end return nil end
local function P(o,k) if not o then return nil end return Q(function() return o[k] end) end
local function S(v)
 if v==nil then return '-' end
 if type(v)=='number' then return string.format('%.3f',v) end
 local size=Q(function() return v._size end)
 if size then local t={} for i=1,math.min(size,24) do t[#t+1]=tostring(P(v,i)) end return '['..table.concat(t,',')..']' end
 return (tostring(v):gsub('%s+',' '))
end
local function V(o) local p=P(o,'worldPosition') or P(o,'position') if p==nil then return nil end
 local t={} for x in tostring(p):gmatch('[-%d%.e]+') do t[#t+1]=tonumber(x) end
 if #t<3 then return nil end return t end
local function Dist(a,b) if not a or not b then return nil end return math.sqrt((a[1]-b[1])^2+(a[2]-b[2])^2+(a[3]-b[3])^2) end
local function Fields(o,list) local t={} for k,name in list:gmatch('(%S+)=(%S+)') do t[#t+1]=k..'='..S(P(o,name)) end return table.concat(t,' ') end
_TLG_JOG=function()
 local ok,e=pcall(function()
  local dt=Q(MSC_GetGameDelta)
  if not dt or dt<=0 then return end
  steps=steps+1 acc=acc+dt now=now+dt
  if acc<0.1 then return end
  local hz,step=steps/acc,acc/steps
  acc,steps=0,0
  local boy=Q(FindObject,'Player')
  local pos=V(boy)
  if not pos then still=0 return end
  local states,moving,demo={},false,false
  for k,t in pairs(P(P(MissionScript_State,'animation_states'),'Player') or {}) do
   local name=tostring(k)
   states[#states+1]=name..':'..S(t)
   if name:find('^B_move') or name=='B_stand_emergency' or name=='B_stand_yawRot' then moving=true end
   if name:find('DEMO') then demo=true end
  end
  table.sort(states)
  local normal=not demo and not Q(function() return RegionController.IsLoading() end)
   and not Q(MS.BoyIsRidingOn,'Condor') and P(GameFlag,'BoyInCage')~=1
  local sen=Q(FindObject,'Player_sensor-ext')
  local ai=Q(function() return Ai2.Utils.GetPlayerAI() end)
  local aisen=Q(function() return MS.SearchObject('F:Player | EXT:PlayerAi2SensorExt') end)
  local condor=Q(FindObject,'Condor')
  local mode=Q(function() return Ai2.Utils.GetCondorAIProps().aiModeCurrent.name end)
  local line='t='..S(now)..' step_ms='..S(step*1000)..' hz='..string.format('%.0f',hz)
   ..' pos='..S(pos[1])..','..S(pos[2])..','..S(pos[3])..' states='..table.concat(states,' ')
   ..' clip='..S(P(ai,'SelectedClipName'))..' '
   ..Fields(sen,'stick=AnalogStickLeft_NormMagnitude raw=AnalogStickLeft_rawInput stickvel=AnalogStickLeft_InputVelocity virtual=AnalogStickLeft_ActiveVirtualFlag yaw=AnalogStickLeft_degreeYawAngularMS yaw2=AnalogStickLeft_degree2YawAngularMS yawlast=AnalogStickLeft_degreeYawAngularMSToLastInput speed=Move_velocityXZ speeddir=Move_velocityXZAngleMS ground=Ground_IsDetect slope=Ground_Angle wall=Wall_IsDetectFront walldist=Wall_DistanceToFront volumes=Volume_DetectTags additive=ActiveAdditiveStates userdata=PartialStateUserData')
   ..' '..Fields(ai,'findBySoldier=findBySoldier findSoldier=findSoldier virtualPad=virtualPadDir')
   ..' '..Fields(aisen,'graphFindBySoldier=findBySoldier graphFindSoldier=findSoldier isCursed=isCursed isTired=isTired')
   ..' watch='..S(Q(function() return Permanents.watchSubTypes end))
   ..' tricoMode='..S(mode)..' tricoDist='..S(Dist(pos,V(condor)))
  n=n+1 ring[(n-1)%20+1]={pos=pos,line=line}
  if normal and (moving or _TLG_JOGTEST) then still=still+1 else still=0 end
  if still<15 or now-last<10 then return end
  for i=0,14 do local r=ring[(n-1-i)%20+1] if not r or Dist(r.pos,pos)>0.05 then return end end
  last=now
  local stage=tostring(P(GameFlag,'Stage'))..' '..tostring(P(GameFlag,'Scene'))
  L('jog record stage='..stage..' now: '..line)
  for i=19,1,-1 do local r=n-i>0 and ring[(n-1-i)%20+1] if r then L('jog before -'..string.format('%.1f',i/10)..'s '..r.line) end end
 end)
 if not ok then errs=errs+1 if errs<5 then L('jog error: '..tostring(e)) end if errs>50 then UnRegisterTick(_TLG_JOG) _TLG_JOG=nil L('jog trap off: errors') end end
end
RegisterTick(_TLG_JOG)
L('jog trap armed')
)";
// Grip auto test (TLG_GRIP_AUTO=1): every time the boy is off Trico for 3 s, put him just above
// Trico's left thigh (offset from the 5090 hold, 2026-11-09) and count what follows.
bool GripAutoWanted() {
    static const bool want = [] {
        const char* env = std::getenv("TLG_GRIP_AUTO");
        return env && *env && std::string_view(env) != "0";
    }();
    return want;
}
constexpr std::string_view GripAutoLua = R"(
if _TLG_GAUTO then pcall(UnRegisterTick,_TLG_GAUTO) _TLG_GAUTO=nil end
local t0,off,places,rags,hold,lastst,lastsum,pend=nil,nil,0,0,0,nil,0,nil
local pat,th,td,tf,tr,ntrial,nbad,gp,gat=nil,0,0,0,false,0,0,nil,nil
local jat,nmiss,jdown,jdone=nil,0,nil,nil
local function Trial() if not pat then return end ntrial=ntrial+1 local miss=_TLG_GJUMP and not tr local bad=not miss and ((td>th) or tf>0) if bad then nbad=nbad+1 end if miss then nmiss=nmiss+1 end
 L(string.format('grip auto trial %d hang=%d default=%d fell=%d result=%s (bad %d of %d, miss %d)',ntrial,th,td,tf,miss and 'MISS' or (bad and 'SLIP' or 'HOLD'),nbad,ntrial-nmiss,nmiss)) end
local function Q(f,...) local ok,v=pcall(f,...) if ok then return v end return nil end
local function V(o) if not o then return nil end local ok,p=pcall(function() return o.worldPosition or o.position end)
 if not ok or p==nil then return nil end local t={} for n in tostring(p):gmatch('[-%d%.e]+') do t[#t+1]=tonumber(n) end
 if #t<3 then return nil end return t end
_TLG_GAUTO=function()
 local ok,e=pcall(function()
  local clk=Q(os.clock) or 0
  if not t0 then t0=clk end
  if _TLG_NOCAM and clk-(_TLG_CAMT or -9)>=0.5 then _TLG_CAMT=clk Q(MS.SetDisableVolume,'GameCameraVolume_TC_CommonTricoNotice') Q(MS.SetDisableVolume,'GameCameraVolume_BoyStandAfterDemo') end
  if _TLG_GREPLAY then local st=tostring(Q(MS.BoyGetDynamicsState)) local ride=Q(MS.BoyIsRidingOn,'Condor') and 1 or 0
   if st~=_TLG_RST or ride~=_TLG_RRIDE then _TLG_RST=st _TLG_RRIDE=ride local bp=V(Q(FindObject,'Player')) L(string.format('grip replay state %s ride=%d t=%.2f pos=%s',st,ride,_TLG_RGO and clk-_TLG_RGO or -1,bp and string.format('%.2f,%.2f,%.2f',bp[1],bp[2],bp[3]) or '?')) end
   if st=='Ragdoll' then _TLG_RFELL=true end
   if not _TLG_RGO and st=='Default' and clk-t0>=1 then _TLG_RGO=clk _TLG_RFELL=nil L('grip replay go') end
   if _TLG_RGO and not _TLG_RDONE and clk-_TLG_RGO>=26 then _TLG_RDONE=true L(string.format('grip replay result %s (ride=%d fell=%s)',(ride==1 and not _TLG_RFELL) and 'HOLD' or 'SLIP',ride,tostring(_TLG_RFELL))) L('grip auto done') end
   return end
  if _TLG_GPASS then return end
  local st=tostring(Q(MS.BoyGetDynamicsState))
  local ride=Q(MS.BoyIsRidingOn,'Condor') local body=Q(MS.BoyIsRidingOn_OnlyBody,'Condor')
  if st=='Ragdoll' and lastst~='Ragdoll' then rags=rags+1 tf=tf+1 L('grip auto ragdoll '..rags) end
  local ws=_TLG_GJUMP and jdone or pat
  if ws and not pend and clk-ws<(_TLG_GJUMP and 15 or 4) and (not _TLG_GJUMP or ride or body or tr) then if ride or body then tr=true end if tr then if st=='Hang' then th=th+1 elseif st=='Default' then td=td+1 end end end
  if jat and clk-jat>=18 and not jdown then jdown=clk L('grip auto jump') elseif jdown and clk-jdown>=0.25 then L('grip auto jumpend') jdown=nil jat=nil jdone=clk off=clk end
  if _TLG_GJUMP and jdone and pat and clk-jdone>=15 then L(string.format('grip auto result %s (on=%s fell=%d hang=%d default=%d)',((ride or body) and tf==0) and 'HOLD' or (tr and 'SLIP' or 'MISS'),tostring(ride or body),tf,th,td)) pat=nil L('grip auto done') end
  lastst=st
  local dt=Q(MSC_GetGameDelta) or 0
  if ride or body then off=nil hold=hold+dt else off=off or clk end
  if pend and clk-pend>=(_TLG_GJUMP and 2 or 0.1) then pend=nil Q(MS.BoyMissionCommand,'ctrl_B_respawn','B_stand') L('grip auto release') end
  if (ride or body) and not pat then _TLG_GRS=_TLG_GRS or clk else _TLG_GRS=nil end
  local cyc=_TLG_GCYCLE
  if clk-t0>20 and st=='Default' and not ride and not body and not pend and not gat and (not pat or clk-pat>4) then local bp=V(Q(FindObject,'Player')) if bp then gp=bp end end
  if gat and (ride or body) and clk-gat>=1.5 and clk-gat<9 and not pend then gat=gat+0.0 Q(MS.BoyRagdollDown) L('grip auto drop again') gat=clk-0.01
  elseif gat and not (ride or body) and st=='Default' then gat=nil
  elseif gat and clk-gat>20 then gat=nil
  elseif cyc and not _TLG_GJUMP and not pat and not pend and not gat and (ride or body) and clk-t0>40 and _TLG_GRS and clk-_TLG_GRS>3 then _TLG_GRS=nil gat=clk Q(MS.BoyRagdollDown) L('grip auto drop (climbed on by himself)')
  elseif cyc and pat and not pend and not gat and (ride or body) and clk-pat>cyc then
   Trial() pat=nil gat=clk Q(MS.BoyRagdollDown) L('grip auto drop')
  elseif not gat and not pend and not jat and not jdown and not (_TLG_GJUMP and places>=1) and clk-t0>15 and st~='Ragdoll' and st~='Boot' and off and clk-off>3 then
   local ai=Q(function() return Ai2.Utils.GetAIProps('Condor').currentInfo.ai2Ext end)
   local bl=ai and V(Q(Ai2.Utils.FindBone,ai,'jt_LegUp_Lf'))
   local bp=_TLG_GJUMP and V(Q(FindObject,'Player'))
   if bl and _TLG_GJUMP and st=='Default' then local fy=(st=='Default' and bp and bp[2]) or -8.35 Trial() pat=clk th,td,tf,tr=0,0,0,false jdone=nil places=places+1 off=clk
    local d=_TLG_GJUMP local x,z=bl[1]-0.955*d,bl[3]-0.296*d if _TLG_GSPOT then x,fy,z=_TLG_GSPOT[1],_TLG_GSPOT[2],_TLG_GSPOT[3] end local yaw=math.deg(math.atan2(bl[1]-x,bl[3]-z))
    Q(MS.BoySetPosition,x,fy+0.05,z) Q(MS.BoySetRotation,0,yaw,0) jat=clk pend=clk
    L(string.format('grip auto jumpplace %d at %.2f,%.2f,%.2f yaw %.0f',places,x,fy,z,yaw))
   elseif bl and not _TLG_GJUMP then Trial() pat=clk th,td,tf=0,0,0 places=places+1 off=clk pend=clk
    Q(MS.BoySetPosition,bl[1]-1.13,bl[2]+0.2,bl[3]-0.35)
    L(string.format('grip auto place %d at %.2f,%.2f,%.2f',places,bl[1]-1.13,bl[2]+0.2,bl[3]-0.35)) end
  end
  if _TLG_GJUMP and clk-(_TLG_MLOG or 0)>=1 then _TLG_MLOG=clk
   local w=Q(MS.CondorAI2Work) local c2=w and w.TC_Care2_Clear
   local function vf(n) local o=Q(FindObject,n) if not o then return 'none' end local ok,f=pcall(function() return tostring(o.Flags) end) return ok and f or '?' end
   L(string.format('grip mood care2=%s deny3=%s deny1=%s ffall=%s shock=%s',tostring(c2),vf('TC_B_bhv_deny_climb_03'),vf('TC_B_bhv_deny_climb_01'),vf('TC_B_bhv_climb_forcedFall_01'),tostring(w and w.TC_ShockBallType))) end
  if clk-lastsum>=10 then lastsum=clk L(string.format('grip auto sum t=%.0f places=%d ragdolls=%d hold=%.1fs',clk-t0,places,rags,hold)) end
 end)
 if not ok then L('grip auto error: '..tostring(e)) end
end
RegisterTick(_TLG_GAUTO)
L('grip auto armed')
)";


// Launcher "Start at..." (TLG_START_POINT=<stage>:<area>): a second after the title screen shows,
// the next LoadCheckPoint is pointed at the point's scene and CONTINUE is chosen, as the game's
// aging test does (tools/scene-check WARP_LUA). The launcher puts the player's save back after.
const TlgFun::Point* StartPoint() {
    static const TlgFun::Point* point = [] () -> const TlgFun::Point* {
        const char* env = std::getenv("TLG_START_POINT");
        if (!env || !*env) return nullptr;
        const std::string_view want(env);
        for (const auto& p : TlgFun::Points) {
            if (want == std::string(p.stage) + ":" + p.area) return &p;
        }
        std::printf("Fun: start point %s is not in the list\n", env);
        return nullptr;
    }();
    return point;
}
std::atomic<bool> start_due_set{false};
std::chrono::steady_clock::time_point start_due;

// A save from before Trico's armour came off (chapter 2) keeps the fur under it hidden, and the
// game shows it again only at that moment (s02_02). A later start point skips the moment, so the
// same effect is connected once the target stage runs ("fun start fur" from the retarget below).
std::atomic<bool> fur_wanted{false};
std::atomic<bool> fur_due_set{false};
std::chrono::steady_clock::time_point fur_due;

bool PastArmour(const TlgFun::Point* p) {
    for (const auto& q : TlgFun::Points) {
        if (std::string_view(q.scene) == "s02_03_Care_Finished_001") return p >= &q;
    }
    return false;
}

std::string FurChunk() {
    static bool done = false;
    if (done || !fur_due_set || std::chrono::steady_clock::now() < fur_due) return {};
    done = true;
    return "\ndo local ok,e=pcall(function()\n"
           "local res=Load('game/objects/chara/skin/condorA/dirty_tc_01/condorA_tc_01')\n"
           "MS.SetDelayProc(function() local c=CharacterMngr:FindCondor('Condor')\n"
           "if c then Connect(c.RootEntity,res) L('fun start fur on') else L('fun start fur: no Trico') end\n"
           "MS.SetDelayProc(function() Disconnect(res) end,1) end,2) end)\n"
           "if not ok then L('fun start fur error: '..tostring(e)) end end\n";
}

std::string StartChunk() {
    static bool done = false;
    if (done || !start_due_set || std::chrono::steady_clock::now() < start_due) return {};
    done = true;
    const TlgFun::Point* p = StartPoint();
    std::printf("Fun: start at %s %s (%s)\n", p->stage, p->area, p->scene);
    const char* fur = PastArmour(p)
        ? "if s0:find('^s01') or c0:find('^s02_01') or c0:find('^s02_02') then L('fun start fur') end "
        : "";
    return std::string("\ndo L('fun start ") + p->stage + " " + p->scene + "')\n"
           "if ControllerMenu and ControllerMenu.Tick then pcall(function() UnRegisterTick(ControllerMenu.Tick) "
           "DelayExec(function() GUI_DrawText(0,0,1,1,'0x0',' ') end) end) end\n"
           "local orig=LoadCheckPoint\n"
           "LoadCheckPoint=function(...) LoadCheckPoint=orig local r=orig(...) "
           "local s0,c0=tostring(GameFlag.Stage),tostring(GameFlag.Scene) "
           "GameFlag.Stage,GameFlag.Scene='" + p->stage + "','" + p->scene + "' "
           "L('fun start retarget '..GameFlag.Stage..' '..GameFlag.Scene..' from '..s0..' '..c0) " +
           fur + "return r end\n"
           "local ok,e=pcall(GameMenu_AutoAsing_SelectTitleContinue)\n"
           "if not ok then L('fun start error: '..tostring(e)) end\nend\n";
}

std::string FunChunk() {
    std::string code = StartChunk() + FurChunk();
    std::lock_guard lock(fun_mutex);
    return code + std::exchange(fun_queue, {}) + std::exchange(eye_pending, {}) + std::exchange(size_pending, {}) + std::exchange(cam_pending, {});
}

// The extra Tricos are named Condor00, Condor01, ..., the enemy ones EnemyCondor00, ... (CreateParam
// addNumberToName). Both count to the one limit: they share the physics room.
constexpr std::string_view FunCount =
    "local function FunCount() local n=0 for i=0,29 do for _,f in ipairs({'Condor%02d','EnemyCondor%02d'}) do "
    "local ok,o=pcall(FindObject,string.format(f,i)) if ok and o then n=n+1 end end end return n end\n";

// Wider than 16:9 the resolution patch widens the UI canvas to 1080*W/H (tlg_patches.py); the
// subtitle layout still centers on 1920, so shift it right by half the extra width.
int SubtitleShift() {
    const char* resolution = std::getenv("TLG_RESOLUTION_PATCH");
    int width = 0, height = 0;
    if (!resolution || std::sscanf(resolution, "%dx%d", &width, &height) != 2 || height <= 0 ||
        width * 9 <= height * 16)
        return 0;
    const int ui_width = static_cast<int>(1080.0 * width / height + 0.5);
    return (ui_width - 1920) / 2;
}

// Taller than 16:9 with the engine-to-Vulkan backend the resolution patch makes the UI canvas 1920
// x 1920*H/W (tlg_patches.py --tall-ui; the launcher passes the applied canvas in TLG_UI_CANVAS).
// The subtitle layout still sits on 1080 lines from the top, so move it down by half the extra
// height: where the normal renderer's centred 16:9 interface box puts it.
int SubtitleDrop() {
    const char* canvas = std::getenv("TLG_UI_CANVAS");
    int width = 0, height = 0;
    if (!canvas || std::sscanf(canvas, "%dx%d", &width, &height) != 2 || height <= 1080)
        return 0;
    return (height - 1080) / 2;
}

// Screen shape over 16:9, 1 up to 16:9: how much wider the game draws the button-hint glow.
double WideFactor() {
    const char* resolution = std::getenv("TLG_RESOLUTION_PATCH");
    int width = 0, height = 0;
    if (!resolution || std::sscanf(resolution, "%dx%d", &width, &height) != 2 || height <= 0 ||
        width * 9 <= height * 16)
        return 1.0;
    return (width * 9.0) / (height * 16.0);
}

// Copies the saves to savedata_backups/<time>-<tag> (the game runs in the user folder), where the
// launcher's save manager lists them and can restore one. A failed copy only logs.
void BackupSaves(const char* tag) {
    namespace fs = std::filesystem;
    std::error_code error;
    if (!fs::is_directory("savedata", error)) return;
    char name[64];
    const std::time_t now = std::time(nullptr);
    std::strftime(name, sizeof(name), "%Y%m%d-%H%M%S-", std::localtime(&now));
    const std::string folder = std::string(name) + tag;
    const fs::path target = fs::path("savedata_backups") / folder;
    const fs::path temp = fs::path("savedata_backups") / (folder + ".copying");
    fs::create_directories("savedata_backups", error);
    fs::remove_all(temp, error);
    fs::copy("savedata", temp, fs::copy_options::recursive, error);
    if (!error) fs::rename(temp, target, error);
    if (error) {
        std::printf("Saves: backup (%s) failed: %s\n", tag, error.message().c_str());
        fs::remove_all(temp, error);
    } else {
        std::printf("Saves: backed up to %s\n", target.string().c_str());
    }
}

// Mods > All treasures writes to the save: before its first unlock ever (no *-treasures backup yet),
// the saves are copied, so the old state can come back through the launcher's save manager.
void BackupBeforeTreasures() {
    namespace fs = std::filesystem;
    static bool done = false;
    if (done) return;
    done = true;
    std::error_code error;
    for (fs::directory_iterator it("savedata_backups", error), end; !error && it != end; it.increment(error)) {
        const std::string name = it->path().filename().string();
        if (name.size() > 10 && name.compare(name.size() - 10, 10, "-treasures") == 0) return;
    }
    BackupSaves("treasures");
}

std::string SetChunk() {
    static const int subtitle_shift = SubtitleShift();
    static const int subtitle_drop = SubtitleDrop();
    const auto& s = TlgSettings::Get();
    if (s.mod_treasures.load()) BackupBeforeTreasures(); // before the Lua below unlocks anything
    std::string code(Prelude);
    code += TlgLab::Lua(s.wind_skip.load());
    code += DevChunk();
    code += FunChunk();
    // tabnul's s14 column cap: only when the root fix is not loaded (lua_patches.json StayCondor rule, engine.db
    // COLUMN-JUMP-120). The rules load on both renderers (native_hooks.cpp IsGameHook) unless TLG_LUA_TIME=0, or on the old
    // renderer TLG_GAME_HOOKS=0.
    static const bool root_fix = [] {
        const char* lua_time = std::getenv("TLG_LUA_TIME");
        const char* vkb = std::getenv("TLG_VKB");
        const char* game_hooks = std::getenv("TLG_GAME_HOOKS");
        const bool rules = lua_time == nullptr || lua_time[0] != '0';
        const bool hooks = (vkb != nullptr && vkb[0] == '1') || game_hooks == nullptr || game_hooks[0] != '0';
        return rules && hooks;
    }();
    // Beam slide turns: the wait at the turn planner (SlideTurnLua) on every build; TLG_LEGACY_COLUMN_CAP=1 the old s14 cap.
    static const bool legacy_column_cap = [] {
        const char* e = std::getenv("TLG_LEGACY_COLUMN_CAP");
        return e != nullptr && e[0] == '1';
    }();
    if (legacy_column_cap) {
        if (!root_fix) code += ColumnCapLua;
    } else {
        code += SlideTurnLua;
    }
    code += MischiefLua;
    code += std::string("_TLGMISCHIEF=") + (s.mod_mischief.load() ? "true" : "false") +
            " _TLGTRUSTON=" + (s.trust_meter.load() != 0 ? "true" : "false") + "\n";
    code += PerRun;
    // Proof that the game's exit list ran (config and perpetual data are saved there, gameflag.lua).
    code += "if not _TLGEXITCB and type(ExitCallback)=='table' then _TLGEXITCB=true "
            "ExitCallback:Add(function() L('exit callbacks ran') end) end\n";
    code += std::string("_TLGQA_PAD=") + (s.combo_qa.load() == TlgSettings::PadComboQa ? "true" : "false") + "\n";
    char line[1024];
    const int length = std::snprintf(line, sizeof(line),
                  "local function Area() local pp,cs=FindObject('_default_env_pp'),FindObject('_default_env_cs')\n"
                  "Scale(pp,'bloom','bloomAmount',%d) Feature(pp,'Bloom',%d)\n"
                  "Scale(pp,'ao','saoIntensity',%d,XY) Feature(pp,'SSAO',%d)\n"
                  "Scale(pp,'ssr','ssrStrength',%d) Feature(pp,'SSR',%d)\n"
                  "Scale(pp,'blur','cameraBlurScale',%d) Feature(pp,'CameraBlur',%d)\n"
                  "Scale(pp,'vig','vignetteParams',100,XZ,%.4f)\n"
                  "Scale(pp,'sharp','sharpenScale',%d)\n"
                  "Scale(pp,'fogd','fogParam',%d,XY)\n"
                  "Scale(pp,'lvca','lightVolumeChromaticAberration',%d,X)\n"
                  "Scale(cs,'shd','splitDistances',%d,ALL,nil,%s)\n"
                  "end Area() _TLGAREA=%s\n"
                  "Feathers(%d) Fur(%d) Fov(%d) Grass(%s) BoyWind(%d) TreeWind(%d)\n",
                  s.bloom.load(), s.bloom.load(), s.ssao.load(), s.ssao.load(), s.ssr.load(),
                  s.ssr.load(), s.motion_blur.load(), s.motion_blur.load(),
                  s.vignette.load() * 0.01, std::min(s.game_sharpen.load(), 100),
                  s.fog_distance.load(), s.haze_fringe.load(),
                  std::clamp(s.shadow_distance.load(), 10, 100),
                  s.shadow_lite.load() ? "{-1}" : "nil", LegacyAreaTick() ? "nil" : "Area",
                  s.trico_feathers.load(),
                  std::clamp(s.trico_fur.load(), 0, 500), s.fov.load(),
                  s.grass_smooth.load() ? "true" : "false", s.boy_wind.load(), s.tree_wind.load());
    if (length < 0 || length >= int(sizeof(line))) {
        std::printf("Lua: settings line cut at %zu of %d characters\n", sizeof(line) - 1, length);
    }
    code += line;
    // Arico Engine with its own anti-aliasing (DLAA, FSR 3.1, FSR 4, XeSS, TAA; native_vkb_aa.h): the game's own AA entry
    // is turned off, as the engine's AA does that job (box 12-14: +3 to +4% FPS; Steam Deck profiles 12-17). It comes back
    // when the engine's AA is off. Feature() only puts back what it took away; the default renderer is not touched.
    if (Core::Vkb::On()) code += Core::Vkb::Aa::On() ? "Feature(pp,'AA',0)\n" : "Feature(pp,'AA',100)\n";
    code += "Drool(" + std::to_string(std::clamp(s.trico_drool.load(), 0, 2)) + ") Helmet(" +
            std::to_string(std::clamp(s.trico_helmet.load(), 0, 4)) + ") Dome()\n";
    code += std::string("Plays(") + (s.mod_plays.load() ? "true" : "false") + ") ThrowUp(" +
            std::to_string(s.mod_throw_up.load() ? 1 : 0) + ") _TLGHINTS=" +
            (s.mod_hints.load() ? "true" : "false") + " _TLGHIDEHINTS=" +
            (s.hide_hints.load() ? "true" : "false") + "\n";
    code += std::string("Treasures(") + (s.mod_treasures.load() ? "true" : "false") + ") Horns(" +
            (s.mod_horns.load() ? "true" : "false") + ") BoyLook(" +
            std::to_string(std::clamp(s.boy_look.load(), 0, 11)) + ") Tattoos(" +
            std::to_string(std::clamp(s.boy_tattoos.load(), 0, 4)) + ") Foxtail(" +
            (s.mod_foxtail.load() ? "true" : "false") + ") ButtonIcons(" +
            std::to_string(s.IconMode()) + "," + std::to_string(WideFactor()) + "," +
            std::to_string(TlgKeycaps::Version()) + "," + TlgKeycaps::PadRemapLua() + ")\n";
    if (subtitle_shift || subtitle_drop) {
        // Re-applied every tick: SubtitleSystem:Initialize resets it to (0, -OFFSET_Y). The second
        // value is the offset upwards, so the drop is added to the game's -OFFSET_Y.
        std::snprintf(line, sizeof(line),
                      "if Subtitle_SetParam then Subtitle_SetParam(%d,-(SubtitleSystem and "
                      "SubtitleSystem.OFFSET_Y or 64)+%d) end\n",
                      subtitle_shift, subtitle_drop);
        code += line;
    }
    code += "LabApply()\nend\n";
    return code;
}

bool StartsWith(const char* buffer, uint64_t size, std::string_view prefix) {
    return size >= prefix.size() && std::memcmp(buffer, prefix.data(), prefix.size()) == 0;
}

// Development: every chunk the game loads is written to the folder named by TLG_LUA_DUMP.
void Dump(const char* buffer, uint64_t size, const char* name) {
    static const char* dir = std::getenv("TLG_LUA_DUMP");
    static int count = 0;
    if (!dir) return;
    std::string file = name ? name : "chunk";
    for (char& c : file)
        if (c == '/' || c == '\\' || c == ':' || c == '@' || c == '=') c = '_';
    std::filesystem::create_directories(dir);
    std::ofstream(std::string(dir) + "/" + std::to_string(count++) + "_" + file, std::ios::binary)
        .write(buffer, static_cast<std::streamsize>(size));
}

// Debug menus (setting level_select): the GoldHEN "Level Select + QA Menu" patch by illusionyy
// and DanielSvoboda, applied to the source. Startup gets the QA menu (in game: hold L1, press
// L3); the title menu's press-build level select is enabled (hold L1 as the menu closes).
// The game is paused while the QA menu is open. The menu also closes itself when a stage is
// picked, so its Hide resumes: paused, the new stage's fade-in (a game-time delay) never came.
constexpr std::string_view QaMenu = R"(
if not _TLGQA then _TLGQA=true
local function Registered(f) for _,v in ipairs(tick_funcs) do if v==f then return true end end return false end
_TLGQA_TOGGLE=function()
  if Registered(ControllerMenu.Tick) then
    if ControllerMenu.Hide then ControllerMenu.Hide() end
  else _TLGQA_UNLOAD=true DelayExec(function() RegisterTick(ControllerMenu.Tick) end) luaCommand("trico pause") end
end
-- _TLGQA_PAD (settings tick): the Controls combo is the default L1+L3, read here through the game's
-- pad (keyboard keys too); another combo comes from the controller through TlgFun::ToggleQaMenu.
RegisterTick(function()
  if _TLGQA_PAD~=false and MS.PadGetHold(PadButton.L1) and MS.PadGetDown(PadButton.L3) then _TLGQA_TOGGLE() end
end)
Load("game/scripts/_editor/ControllerMenu")
local hide = ControllerMenu.Hide
ControllerMenu.Hide = function() hide() luaCommand("trico resume") end
end
)";

/// Edits game chunk `name` for the debug menus and the bridge fix; true when it changed.
// Mods > Cut narrator hints (tlg.ini mod_hints): the narrator lines cut on 2016-09-20 ("cut at
// genDESIGN's request", common/hintlist.lua) whose triggers still run in the stage scripts; only
// the play call is commented out. Each such call, and a commented SubTitleForcePlay() just above it,
// becomes "if _TLGHINTS then ... end" in every load, so the switch works at once (the settings tick
// sets _TLGHINTS); off, the scripts do what the game's own do. The hint table stays as it is (the
// hints trophy counts its entries).
bool CutHints(std::string& patched, std::string_view name) {
    if (name.find("/stages/") == std::string_view::npos || !name.ends_with("missionScript.lua")) {
        return false;
    }
    static constexpr std::string_view Ids[] = {
        "s03/S03_CA_HNT_V_0021", "s03/S03_CA_HNT_V_0110", "s03/S03_CA_HNT_V_0120",
        "s06/S06_FB_HNT_V_0040", "s06/S06_FB_HNT_V_0080", "s06/S06_FB_HNT_V_0092",
        "s07/S07_AL_HNT_V_0050", "s08/S08_LT_HNT_V_0031", "s08/S08_LT_HNT_V_0040",
        "s09/S09_FB2_HNT_V_0060", "s10/S10_PI_HNT_V_0030", "s10/S10_PI_MRY_V_0040",
        "s10/S10_PI_MRY_V_0060", "s11/S11_CC_HNT_V_0020", "s11/S11_CC_HNT_V_0051",
        "s11/S11_CC_HNT_V_0060", "s13/S13_FF_HNT_V_0001", "s13/S13_FF_HNT_V_0033",
        "s14/S14_CH_HNT_V_0120", "s14/S14_CH_HNT_V_0130", "s14/S14_CH_HNT_V_0140",
        "s15/S15_SF_HNT_V_0030", "s15/S15_SF_HNT_V_0040"};
    static constexpr std::string_view On = "if _TLGHINTS then ";
    // Wraps the commented call that starts on the line holding `at`: true if it was one.
    const auto wrap = [&](size_t at, std::string_view call) {
        const size_t line = patched.rfind('\n', at) + 1; // npos + 1 == 0
        size_t c = patched.find_first_not_of(" \t", line);
        if (c == std::string::npos || patched.compare(c, 2, "--") != 0) return false;
        const size_t code = patched.find_first_not_of(" \t", c + 2);
        if (code == std::string::npos || patched.compare(code, call.size(), call) != 0) return false;
        const size_t close = patched.find(')', code);
        const size_t eol = patched.find('\n', code);
        if (close == std::string::npos || close > eol) return false;
        patched.insert(close + 1, " end");
        patched.replace(c, 2, On);
        return true;
    };
    // False when the line holding `at` sits where Lua takes no statement: the code line above it ends
    // in '{' or ','. s09 lists its lines as notes at the top of a state table, before the real call.
    const auto statement = [&](size_t at) {
        size_t line = patched.rfind('\n', at) + 1;
        while (line > 0) {
            const size_t prev = line >= 2 ? patched.rfind('\n', line - 2) + 1 : 0;
            std::string_view text(patched.data() + prev, line - 1 - prev);
            text = text.substr(0, text.find("--"));
            const size_t last = text.find_last_not_of(" \t\r");
            if (last != std::string_view::npos) return text[last] != '{' && text[last] != ',';
            line = prev;
        }
        return true;
    };
    int done = 0;
    for (const std::string_view id : Ids) {
        size_t at = patched.find(id);
        while (at != std::string::npos &&
               (at == 0 || (patched[at - 1] != '"' && patched[at - 1] != '\'') || !statement(at))) {
            at = patched.find(id, at + 1);
        }
        if (at == std::string::npos) continue;
        const size_t line = patched.rfind('\n', at) + 1;
        if (!wrap(at, "MS.SubTitleStart(")) {
            std::printf("Lua: cut hint %.*s not as expected, left out\n", int(id.size()), id.data());
            continue;
        }
        ++done;
        // The commented SubTitleForcePlay() of the same block (at most 4 lines up).
        size_t up = line;
        for (int n = 0; n < 4 && up > 1; ++n) {
            up = patched.rfind('\n', up - 2) + 1;
            const size_t f = patched.find("MS.SubTitleForcePlay()", up);
            if (f != std::string::npos && f < patched.find('\n', up)) {
                wrap(f, "MS.SubTitleForcePlay(");
                break;
            }
            if (patched.find("SubTitleStart", up) < patched.find('\n', up)) break;
        }
    }
    if (done) std::printf("Lua: cut narrator hints: %d in %.*s\n", done, int(name.size()), name.data());
    return done > 0;
}

bool GameEdits(std::string& patched, std::string_view name) {
    const auto& s = TlgSettings::Get();
    if (name == "data_trico/game/scripts/stages/common/lights/missionGI.lua") {
        if (LegacyAreaTick()) {
            std::printf("Lua: area look settings at the tick only (TLG_LEGACY_AREA_TICK=1)\n");
            return false;
        }
        patched += AreaWriteWrap; // issue 365, see LegacyAreaTick
        return true;
    }
    if (s.level_select && name == "data_trico/game/scripts/startup.lua") {
        patched += QaMenu;
        return true;
    }
    if (name == "data_trico/game/scripts/common/PauseMenuUI.lua") {
        // The pause menu tells the overlay when it opens and closes: the quit hint shows meanwhile.
        static constexpr std::string_view Open = "GameMenu_Start(\"PauseMenu\")";
        static constexpr std::string_view Close = "isGameMenuView = false";
        const size_t open = patched.find(Open);
        if (open == std::string::npos) {
            return false;
        }
        patched.insert(open + Open.size(), " do local f=(loadstring or load)('--TLGPAUSE1') if f then f() end end");
        for (size_t at = patched.find(Close); at != std::string::npos; at = patched.find(Close, at + 1)) {
            patched.insert(at + Close.size(), " do local f=(loadstring or load)('--TLGPAUSE0') if f then f() end end");
        }
        // How much the Controls screen shows, for our Xbox and keyboard pictures of it.
        static constexpr std::string_view Guide = ".guideProgressNumber = ";
        for (size_t at = patched.find(Guide); at != std::string::npos; at = patched.find(Guide, at + 1)) {
            const size_t digit = at + Guide.size();
            if (digit < patched.size() && patched[digit] >= '0' && patched[digit] <= '9') {
                patched.insert(digit + 1, std::string(" do local f=(loadstring or load)('--TLGGUIDE") + patched[digit] + "') if f then f() end end");
            }
        }
        // The PC Settings row ends the pause (its own end request) at the menu's next tick.
        static constexpr std::string_view Update = "Update = function(self)";
        if (const size_t at = patched.find(Update); at != std::string::npos) {
            patched.insert(at + Update.size(), " do local f=(loadstring or load)('--TLGDOOR') if f then f() end end");
        }
        return true;
    }
    static constexpr std::string_view SettingFile = "/common/gamemenusetting.lua";
    if (name.size() >= SettingFile.size() &&
        std::equal(SettingFile.begin(), SettingFile.end(), name.end() - SettingFile.size(),
                   [](char a, char b) { return a == std::tolower(static_cast<unsigned char>(b)); })) {
        // The PC Settings row of the Options lists (src/probe.c): one part per list, the unused Exit
        // Game model (its text is the overlay's). Title: half way between Copyright and Back;
        // pause: the free row above Back, or Treasure's row when the list has no Treasure.
        static constexpr std::string_view Back = "\"OptionMenu_ITEM_RETURN2\"";
        const size_t back = patched.find(Back);
        const size_t entry = back == std::string::npos ? back : patched.rfind('{', back);
        if (entry == std::string::npos) {
            return false;
        }
        patched.insert(entry,
            "{\"option\", \"\", \"OptionMenu_ITEM_PC2\", \"game/objects/ui/gamemenu/model/SYS_EXITGAME\", 960.0, 660.0, \"Center\", 0.0, 0.0, 0.15 }, "
            "{\"option\", \"UseSc2Layout\", \"OptionMenu_ITEM_PC\", \"game/objects/ui/gamemenu/model/SYS_EXITGAME\", \"game/objects/ui/gamemenu/model/SYS_OPTION_ITEM_COPYRIGHT_model_pos\" }, "
            "{\"option\", \"UseSc2Layout\", \"OptionMenu_ITEM_PC3\", \"game/objects/ui/gamemenu/model/SYS_EXITGAME\", \"game/objects/ui/gamemenu/model/SYS_OPTION_ITEM_TREASURE_model_pos\" }, ");
        // The pause menu's Exit row (src/probe.c, issue #164): the disc's own Exit Game picture placed
        // like a stock row, by a layout the launcher makes from the player's Back row layout one row
        // step lower, and its question at the place of the game's other questions (its Yes/No are the
        // Return to title ask's). The models are the launcher's animated copies (SYS_EXITMENU,
        // SYS_QS_EXITMENU, launcher/menu_rows.py): the disc's own have no animation graph, and a
        // row without one never shows.
        static constexpr std::string_view PauseBack = "\"PauseMenu_RETURN\",";
        const size_t pause_back = patched.find(PauseBack);
        const size_t pause_end = pause_back == std::string::npos ? pause_back : patched.find('}', pause_back);
        if (pause_end != std::string::npos) {
            patched.insert(pause_end + 1,
                ", {\"pause\", \"UseSc2Layout\", \"PauseMenu_EXITGAME\", \"game/objects/ui/gamemenu/model/SYS_EXITMENU\", \"game/objects/ui/gamemenu/model/SYS_PAUSE_ITEM_EXITGM_model_pos\" }"
                ", {\"pause\", \"UseSc2Layout\", \"PauseMenu_EXITGAME_Q\", \"game/objects/ui/gamemenu/model/SYS_QS_EXITMENU\", \"game/objects/ui/gamemenu/model/SYS_common_Q_model_pos\" }");
        }
        // The start menu's Exit row (src/probe.c, same issue): the same animated picture, one part
        // for all three of the menu's lists, placed one row step under Options by a layout the
        // launcher makes from the player's Options row layout. Without the layout file the part is
        // not made, and the menu stays the game's own.
        static constexpr std::string_view TitleOptions = "\"TitleMenu_OPTION\"";
        const size_t title_options = patched.find(TitleOptions);
        const size_t title_end = title_options == std::string::npos ? title_options : patched.find('}', title_options);
        if (title_end != std::string::npos) {
            patched.insert(title_end + 1,
                ", {\"title\", \"UseSc2Layout\", \"TitleMenu_EXITGAME\", \"game/objects/ui/gamemenu/model/SYS_EXITMENU\", \"game/objects/ui/gamemenu/model/SYS_EXITGM_model_pos\" }"
                ", {\"title\", \"UseSc2Layout\", \"TitleMenu_EXITGAME_Q\", \"game/objects/ui/gamemenu/model/SYS_QS_EXITMENU\", \"game/objects/ui/gamemenu/model/SYS_common_Q_model_pos\" }");
        }
        return true;
    }
    if (name == "data_trico/game/scripts/common/GameSetupTbl.lua") {
        // Setting texture_cleanup (always marked, the setting is live): both stage loads, a stage
        // start and a restart (continue, checkpoint), end by disconnecting the time blocker.
        // "--TLGLOADED" tells the texture cache (TextureCache::CleanUpAfterLoad).
        static constexpr std::string_view LoadEnd = "Disconnect( GameSetupTbl.timeBlocker )";
        static constexpr std::string_view Loaded =
            " do local f=(loadstring or load)('--TLGLOADED') if f then f() end end";
        bool changed = false;
        for (size_t at = patched.find(LoadEnd); at != std::string::npos;
             at = patched.find(LoadEnd, at + LoadEnd.size() + Loaded.size())) {
            patched.insert(at + LoadEnd.size(), Loaded);
            changed = true;
        }
        // Issue #121 (mirror missing from the boy's hand): StartStage wipes the hide list
        // (Reset_Game -> Reset_Sub_A) without showing what is on it, so an object hidden at that
        // moment stays hidden for good (the mirror in s04-s14). Show the hidden models first. Only the
        // models: the game's PopHidingObject_RecAll also turns physics back on, which mid stage
        // switch made the boy fall through the floors.
        static constexpr std::string_view ResetGame = "self:Reset_Game()";
        if (const size_t at = patched.find(ResetGame); at != std::string::npos) {
            patched.insert(at,
                           "pcall(function() for _, r in pairs(MissionScript_State.stack_Visible_Active) do"
                           " for _, n in ipairs(r.hidden or {}) do local o = FindObject(n)"
                           " if o then o.renderableFlags = '~Hidden' end end end end) ");
            changed = true;
        }
        // A stage started from the QA menu or the Extras tab is loaded on top of the current one (StartStage
        // unloads nothing), so each switch held two stages and ran the GPU heap out of memory.
        // Do what the game's own restart does: disconnect the stage's regions, preload the new
        // ones, then unload what is still disconnected. The common regions stay.
        static constexpr std::string_view Blocker = "self.timeBlocker = CreateTimeBlocker()";
        // shader_prebuild on: a stage load (a stage start, or a restart: continue, checkpoint)
        // begins with the time blocker; "--TLGLOADING" there waits for the background shader
        // build, except the session's first load (the title stage), so the title screen never
        // waits and the first stage played starts with its shaders built. The new engine's
        // pre-build (TLG_VKB=1 with TLG_VKB_SHADER_PREBUILD on: native_vkb_shader_prebuild.h)
        // waits at the same place.
        if (Vulkan::ShaderList::Enabled() || Core::Vkb::Prebuild::HookWanted()) {
            static constexpr std::pair<std::string_view, std::string_view> Loads[] = {
                {"self.timeBlocker = CreateTimeBlocker()",
                 " do local f=(loadstring or load)('--TLGLOADING start '..tostring(name))"
                 " if f then f() end end"},
                {"GameSetupTbl.timeBlocker = CreateTimeBlocker()",
                 " do local f=(loadstring or load)('--TLGLOADING restart') if f then f() end end"},
            };
            for (const auto& [anchor, marker] : Loads) {
                for (size_t at = patched.find(anchor); at != std::string::npos;
                     at = patched.find(anchor, at + anchor.size() + marker.size())) {
                    patched.insert(at + anchor.size(), marker);
                    changed = true;
                }
            }
        }
        static constexpr std::string_view Preloaded =
            "DelayExec( function() self:Start_Stage_2nd_PreloadWait(area) end )";
        const size_t blocker = patched.find(Blocker);
        const size_t preloaded = patched.find(Preloaded);
        if (blocker == std::string::npos || preloaded == std::string::npos || preloaded < blocker) {
            return changed;
        }
        patched.insert(preloaded, "if _TLGQA_UNLOAD then _TLGQA_UNLOAD = nil RegionController.UnloadAll_IfDisconnect() end ");
        patched.insert(blocker + Blocker.size(),
                       " if _TLGQA_UNLOAD then for _, v in ipairs(Class('Region')) do"
                       " if OBJ[v].status ~= 'None' and not string.find(v, 'RG_common') then"
                       " RegionController.Disconnect(OBJ[v].regionName) end end"
                       " self:Disconnect_CommonRegion() end");
        return true;
    }
    if (name.size() >= 15 && name.substr(name.size() - 15) == "GuideSystem.lua") {
        // Hint box text: each hint's text picture is loaded inside its .bod's load callback, so
        // it can arrive after the guide preload is marked done. The boxes were then created
        // without their pictures (short boxes, no text). When a picture arrives after the
        // boxes exist, rebuild them once on the next frame.
        static constexpr std::string_view Anchor = "self:inLoadTexture(data.sequenceName,data";
        static constexpr std::string_view Late =
            " if self.isCreateObj and not self.tlgRegen then self.tlgRegen = true"
            " DelayExec(function() self.tlgRegen = nil GuideSystem:RegenerationGuide() end) end";
        // Hide button hints (tlg.ini hide_hints, issue #84): the engine asks checkDisp each frame
        // whether a hint box may show, but only for hints with a ViewCond of their own (58 of 74).
        // Every hint asks now; one without a ViewCond gets "yes" as before, and while _TLGHIDEHINTS
        // is set (settings tick) all get "no". Their tutorial logic (AchieveCond, norma) runs on.
        static constexpr std::string_view AskSet =
            "if data.Condition.ViewCond ~= nil then sysData.isCallViewCond = true end";
        static constexpr std::string_view Ask = "return sys.Condition.ViewCond(sys.Condition";
        bool hide_done = false;
        if (const size_t k = patched.find(AskSet); k != std::string::npos) {
            if (const size_t a = patched.find(Ask); a != std::string::npos && a > k) {
                patched.insert(a, "if _TLGHIDEHINTS then return false end"
                                  " if sys.Condition.ViewCond == nil then return true end ");
                patched.replace(k, AskSet.size(), "sysData.isCallViewCond = true");
                hide_done = true;
            }
        }
        if (!hide_done) std::printf("Lua: hide hints: GuideSystem.lua not as expected, left out\n");
        size_t at = patched.find(Anchor);
        if (at == std::string::npos) {
            return hide_done;
        }
        int done = 0;
        for (std::string_view set : {std::string_view("data.sysParam.titleTex = tex or FindObject('_error_texture')"),
                                     std::string_view("data.sysParam.subTex = tex or FindObject('_error_texture')")}) {
            const size_t k = patched.find(set, at);
            if (k != std::string::npos) {
                patched.insert(k + set.size(), Late);
                ++done;
            }
        }
        return done == 2 || hide_done;
    }
    if (s.level_select && name == "data_trico/game/scripts/stages/s01_Opening/missionScript.lua") {
        // Only the test guarding the L1 level select, not the press build's other changes.
        static constexpr std::string_view Test = "if gameConfig_buildId_Press==true then";
        static constexpr std::string_view Hold = "if MS.PadGetHold(PadButton.L1) then";
        for (size_t at = patched.find(Test); at != std::string::npos;
             at = patched.find(Test, at + 1)) {
            const size_t next = patched.find_first_not_of(" \t\r\n", at + Test.size());
            if (next != std::string::npos && patched.compare(next, Hold.size(), Hold) == 0) {
                patched.replace(at, Test.size(), "if true then");
                return true;
            }
        }
        return false;
    }
    // Cutscene markers for the bench: the engine sends DemoRoot.NextState on every state change
    // of every cutscene ("demo"): its file, then the state (action_N ... finish, force_finish
    // when skipped). Log it as "Lua: demo <file> <state>". A cutscene can also end without its
    // finish (the flashback fades out before it and hands back to gameplay), so log each mission
    // scene the game enters too: "Lua: mission <stage> <scene>".
    static constexpr std::string_view DemoEvent =
        "function MS_DemoRoot_NextState(ext, act, id, sender, param)";
    static constexpr std::string_view SceneCall = "function MSCore_L_CallState(func, stage, state, et)";
    if (name == "data_trico/game/scripts/common/MissionScript.lua") {
        const size_t demo = patched.find(DemoEvent);
        const size_t scene = patched.find(SceneCall);
        if (demo == std::string::npos || scene == std::string::npos) {
            return false;
        }
        static constexpr std::string_view DemoLog =
            " local f=(loadstring or load)('--TLGLOG demo '..tostring(sender)..' '"
            "..tostring(param)) if f then f() end";
        static constexpr std::string_view SceneLog =
            " if func=='onEnter' then local f=(loadstring or load)('--TLGLOG mission '"
            "..tostring(stage)..' '..tostring(state)) if f then f() end end";
        // The later one first, so the earlier offset stays valid.
        if (demo > scene) patched.insert(demo + DemoEvent.size(), DemoLog);
        patched.insert(scene + SceneCall.size(), SceneLog);
        if (demo < scene) patched.insert(demo + DemoEvent.size(), DemoLog);
        return true;
    }
    // And each fade to black ("Lua: fade out <seconds>"): such a cutscene fades out before the
    // scene change, so the bench can stop measuring where the fade starts.
    static constexpr std::string_view FadeOut =
        "function FadeOut( time, wait, force, cb, force_exec_cb, _system, _useSystemDt )";
    if (name == "data_trico/game/scripts/stages/common/ASC_basic.lua") {
        const size_t at = patched.find(FadeOut);
        if (at == std::string::npos) {
            return false;
        }
        patched.insert(at + FadeOut.size(),
                       " local f=(loadstring or load)('--TLGLOG fade out '..tostring(time))"
                       " if f then f() end");
        return true;
    }
    // Collapsing bridge catch (s10, owner saw Trico grab and drop the boy once, 2026-12-08): log
    // how far the boy's neck is from the jaw when the game decides, and every hold / release.
    // TLG_BRIDGE_CATCH_REACH=<metres> widens the game's 1.1 m (test switch, unset = the game's).
    static constexpr std::string_view MarkerFile = "/condorcommonmarkerevent.lua";
    if (name.size() > MarkerFile.size() &&
        std::equal(MarkerFile.begin(), MarkerFile.end(), name.end() - MarkerFile.size(),
                   [](char a, char b) { return a == std::tolower(static_cast<unsigned char>(b)); })) {
        const auto log = [](const std::string& text) {
            return " do local f=(loadstring or load)('--TLGLOG grip " + text +
                   ") if f then f() end end ";
        };
        const auto after = [&](std::string_view head, const std::string& code) {
            const size_t at = patched.find(head);
            if (at != std::string::npos) {
                patched.insert(at + head.size(), code);
            }
            return at != std::string::npos;
        };
        bool changed = false;
        const size_t catch_at = patched.find("function Ai2.MarkerEventHandler.Trico."
                                             "IsPlayerInAttachMouthVolume_PI_BoyCatch(");
        static constexpr std::string_view Reach = "if len < 1.1 then";
        const size_t at = catch_at == std::string::npos ? catch_at : patched.find(Reach, catch_at);
        if (at != std::string::npos) {
            const char* env = std::getenv("TLG_BRIDGE_CATCH_REACH");
            const float reach = env ? std::strtof(env, nullptr) : 0.0f;
            if (reach > 1.1f && reach < 10.0f) {
                patched.replace(at, Reach.size(),
                                "if len < " + std::to_string(reach) + " then");
                std::printf("Lua: bridge catch reach %.2f m (game 1.1)\n", reach);
            }
            patched.insert(
                at, " local _tv=Ai2.Utils.IsInVolumeByAssetName(props,"
                    "'EventHoldMouthPlayerVolume','Player') and true or false"
                    " local _tk=math.floor(len*4)+(_tv and 1000 or 0)"
                    " if _tk~=_TLG_catch_key then _TLG_catch_key=_tk" +
                        log("catch: kid to mouth '..string.format('%.2f',len)..' m, in mouth "
                            "volume '..tostring(_tv)") +
                        "end ");
            changed = true;
        }
        changed |= after("AttachPlayer = function( _entity, _child, _nextParent, _prevParent, "
                         "_markerEventType, _userData )",
                         log("boy held'"));
        changed |= after("ReleasePlayer = function( _entity, _child )", log("boy released'"));
        return changed;
    }
    // Slow motion at 30 FPS (s06 tail catch, s10 collapsing bridge): _TLGSGS logs "slowmo on"
    // (speed below 1) or "slowmo off" and then sets the speed; tlg_lua_load turns that into a
    // 30 FPS cap (the credits lock switch) until the speed is back or the stage is left.
    static constexpr std::string_view SlowMoWrapper =
        "local function _TLGSGS(v,t) local f=(loadstring or load)("
        "'--TLGLOG slowmo '..((tonumber(v) or 1)<1 and 'on' or 'off')) if f then f() end"
        " return MS.SetGameSpeed(v,t) end ";
    // Bridge fix: the GoldHEN "Collapsing Bridge Freeze Fix" (s10_Pit, cutscene pi_160_p04_A
    // action_1). The slow motion while the bridge collapses can leave the game frozen above
    // 30 FPS. Above 30 FPS it runs capped at 30 (start and end call only); at 30 the game's own
    // slow motion stays (it works at 30, as on PS4).
    static constexpr std::string_view SlowMotion = "MS.SetGameSpeed(0.10, 0.2)";
    // Above 30 FPS, tlg.ini slow_motion (env TLG_SLOW_MOTION wins): 0 = cap at 30 (default),
    // 1 = skip the slow motion (the v0.5.0 behaviour), 2 = the game's slow motion at the full
    // frame rate, no cap (env only).
    // Neither moment needs the cap when the slowed game takes the real frame time as its step (the
    // step hook, every frame rate mode) and the physics moves by exactly that (both played
    // 2026-12-08 on Unlocked), so 0 means full rate. TLG_SLOW_MOTION=0 forces the cap.
    static const char* slow_env = std::getenv("TLG_SLOW_MOTION");
    const bool skip_slow = slow_env ? std::atoi(slow_env) == 1 : s.slow_motion.load() == 1;
    const bool full_rate = slow_env && std::atoi(slow_env) == 2;
    const bool slow_full_rate = full_rate || (!slow_env && !skip_slow && tlg_physics_exact != 0 &&
                                              tlg_step_hook_live != 0);
    if (name == "data_trico/game/scripts/stages/s10_Pit/missionScript.lua") {
        // Log what ended the catch's slow motion: the boy in the mouth, or the game's 1.25 s timer.
        static constexpr std::string_view CatchEnd = "state.f_pi_160_trico = 2";
        const size_t end = patched.find(CatchEnd);
        const bool logged = end != std::string::npos;
        if (logged) {
            patched.insert(end,
                           "do local f=(loadstring or load)('--TLGLOG grip catch: slow motion ends,"
                           " kid in mouth '..tostring(PI_IsPlayerInAttachMouthVolume()))"
                           " if f then f() end end ");
        }
        const size_t at = patched.find(SlowMotion);
        if (at == std::string::npos) {
            return logged;
        }
        if (s.applied_engine_fps.load() <= 30) {
            std::printf("Lua: bridge fix off at 30 FPS (game's own slow motion)\n");
            return logged;
        }
        if (slow_full_rate) {
            std::printf("Lua: bridge: slow motion at the full frame rate\n");
            return logged;
        }
        if (skip_slow) {
            patched.insert(at, "--");
            std::printf("Lua: bridge fix (slow motion skipped)\n");
            return true;
        }
        // Only the start call: the 30 FPS cap stays past the speed reset until the cutscene
        // pi_160_p04_A finishes (tlg_lua_load). Back to the full rate right at the reset, the
        // game crashed at Trico's catch (pi_160_trico action_5, fault 0x2719aa) in a test.
        patched.replace(at, std::string_view("MS.SetGameSpeed(").size(), "_TLGSGS(");
        patched.insert(0, SlowMoWrapper);
        std::printf("Lua: bridge fix (30 FPS during slow motion)\n");
        return true;
    }
    // Tail catch fix: the same freeze on the falling bridge (s06_FallingBridge, mission
    // FB_e02_Demo_003, cutscenes fb_050 action_3 + fb_110 action_1, issues #39/#40). The game
    // rounds its slowed frame time to whole 1/360 s steps and parts of the scene step per frame,
    // so its slow motion (15%) only works at 30 FPS: above that it is choppy, the catch can be
    // missed and the game waits forever. Above 30 FPS every SetGameSpeed in this script goes
    // through _TLGSGS, which caps the frame rate at 30 while the speed is below 1 (the same
    // switch as the credits lock; the next mission scene also ends it).
    if (slow_full_rate && name == "data_trico/game/scripts/stages/s06_FallingBridge/missionScript.lua") {
        std::printf("Lua: tail catch: slow motion at the full frame rate\n");
    }
    if (!slow_full_rate && s.applied_engine_fps.load() > 30 &&
        name == "data_trico/game/scripts/stages/s06_FallingBridge/missionScript.lua") {
        if (skip_slow) {
            static constexpr std::string_view TailJump =
                "game/stages/s06_FallingBridge/demo/fb_110', 'action_1')";
            static constexpr std::string_view TailSlowMotion = "MS.SetGameSpeed(0.15, 0.25)";
            const size_t jump = patched.find(TailJump);
            const size_t at = jump == std::string::npos ? jump : patched.find(TailSlowMotion, jump);
            if (at == std::string::npos) {
                return false;
            }
            patched.insert(at, "--");
            std::printf("Lua: tail catch fix (slow motion skipped)\n");
            return true;
        }
        static constexpr std::string_view Call = "MS.SetGameSpeed(";
        if (patched.find(Call) == std::string::npos) {
            return false;
        }
        for (size_t at = patched.find(Call); at != std::string::npos; at = patched.find(Call, at)) {
            patched.replace(at, Call.size(), "_TLGSGS(");
        }
        patched.insert(0, SlowMoWrapper);
        std::printf("Lua: tail catch fix (30 FPS during slow motion)\n");
        return true;
    }
    return false;
}
} // namespace

extern "C" void tlg_pad_timeline(const char* event); // src/runtime_pad.c: the pad timeline (TLG_PAD_RECORD / TLG_PAD_TIMELINE)

// Set while the slow-motion 30 FPS cap runs (s06 tail catch, s10 bridge): the replaced game step
// (native_game_time.cpp) and the physics carry (probe.c) then stand aside, so the game runs its own
// step in whole 1/360 s units as in the 30 FPS game (tabnul 2d019e33 / 241cf1c3, public issue 131).
extern "C" volatile unsigned char tlg_slowmo_game_step = 0;

// PC Settings row in the pause menu's Options list (src/probe.c, tlg_overlay.cpp): the overlay asks
// for the pause to end; once the game menu is gone, probe.c lets the list draw again next time.
extern "C" volatile int tlg_door_end_pause = 0;
extern "C" void tlg_door_menu_gone(void);
static bool door_pause_ending = false; // game thread only

extern "C" void tlg_lua_status(uintptr_t loadbuffer) {
    original = reinterpret_cast<LoadFn>(loadbuffer);
}

extern "C" __attribute__((sysv_abi)) int tlg_lua_load(void* L, void* options, const char* buffer,
                                                      uint64_t size, const char* name) {
    static constexpr std::string_view Empty = "--";
    if (StartsWith(buffer, size, "--TLGLOG ")) {
        const std::string_view text(buffer + 9, size - 9);
        if (text == "grip replay go") {
            // tlg grip test: play the recorded run + jump (TLG_PAD_REPLAY) once the boy has control.
            if (const char* pf = std::getenv("TLG_PAD_FILE"); pf && *pf)
                if (FILE* f = std::fopen(pf, "w")) { std::fputs("replay ", f); std::fclose(f); }
        }
        if (text == "grip auto release" && std::getenv("TLG_GRIP_JUMP")) {
            // tlg grip test: run forward-right, jump (triangle) after 0.5 s, let go 0.3 s later.
            if (const char* pf = std::getenv("TLG_PAD_FILE"); pf && *pf) {
                std::thread([path = std::string(pf)] {
                    auto put = [&](const char* t) { if (FILE* f = std::fopen(path.c_str(), "w")) { std::fputs(t, f); std::fclose(f); } };
                    std::this_thread::sleep_for(std::chrono::seconds(15)); // let Trico calm down
                    put("lx=230 ly=25 ");
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    put("lx=230 ly=25 triangle ");
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    put("");
                }).detach();
            }
        }
        // Scripted tests (dev): a Lua test script holds the pad ("--TLGLOG pad lx=128 ly=0 triangle").
        // Does nothing unless TLG_PAD_FILE is set.
        if (text.starts_with("pad ")) {
            if (const char* pf = std::getenv("TLG_PAD_FILE"); pf && *pf) {
                if (FILE* f = std::fopen(pf, "w")) {
                    std::fwrite(text.data() + 4, 1, text.size() - 4, f);
                    std::fclose(f);
                }
            }
        }
        if (text.starts_with("mission ") || text.starts_with("demo ") || text.starts_with("fade out")) {
            tlg_pad_timeline(std::string(text).c_str());
        }
        if (text.starts_with("grip ")) {
            static const auto t0 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::printf("Lua: [%.1f ms] %.*s\n", ms, static_cast<int>(text.size()), text.data());
        } else
            std::printf("Lua: %.*s\n", static_cast<int>(text.size()), text.data());
        if (text.starts_with("jog ")) { // the jog trap's records also go into a file of their own
            static const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "jog_trap.txt";
            std::ofstream(path, std::ios::app) << std::time(nullptr) << ' ' << text << '\n';
        }
        std::fflush(stdout);
        // tlg: "mission <stage> <scene>" starts a new scene, so diagnostics that report per
        // scene (TLG_WRITE_ATTRIB) can close their window here instead of on a wall clock. Only
        // the stage's own scenes: the game also enters helper scenes all the time ("_Worker ...",
        // "_tmp ...", "<stage> sub_...") and each of those would cut the report into fragments of
        // a tenth of a second.
        // Tail catch fix: 30 FPS while the falling bridge's slow motion runs (see PatchChunk).
        static bool slowmo = false;
        if (text == "slowmo on" || text == "slowmo off") {
            slowmo = text == "slowmo on";
            TlgSettings::Get().credits_fps_lock = slowmo ? 30u : 0u;
            tlg_slowmo_game_step = slowmo;
        }
        // Column jump fix (s14, see PatchChunk): 30 FPS while Trico's column slide turn runs.
        static bool column = false;
        if (text == "column cap on" || text == "column cap off") {
            column = text == "column cap on";
            TlgSettings::Get().credits_fps_lock = (slowmo || column) ? 30u : 0u;
        }
        // Bridge fix (s10): the cap ends with the slow-motion cutscene, not the speed reset.
        if (slowmo && text.starts_with("demo game/stages/s10_Pit/demo/pi_160_p04_A ") &&
            text.find("finish") != std::string_view::npos) {
            slowmo = false;
            tlg_slowmo_game_step = 0;
            TlgSettings::Get().credits_fps_lock = 0u;
            std::printf("Lua: bridge fix: 30 FPS cap ends with pi_160_p04_A\n");
        }
        if (!start_due_set && StartPoint() &&
            text.starts_with("demo game/stages/s01_OpeningA/demo/opA_010 titleScreen")) {
            start_due = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            start_due_set = true;
        }
        if (text == "fun start fur") {
            fur_wanted = true;
        }
        if (fur_wanted && !fur_due_set && text.starts_with("mission ") &&
            text.substr(8).starts_with(StartPoint()->stage)) {
            fur_due = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            fur_due_set = true;
        }
        // Restored trophy (MischiefLua): only while the switch is on.
        if (text == "trophy mischief" && TlgSettings::Get().mod_mischief.load()) {
            const bool fresh = TlgTrophy::Unlock(TlgTrophy::Mischief);
            std::printf("Trophies: restored trophy Mischief %s\n", fresh ? "unlocked" : "was already unlocked");
        }
        if (text.starts_with("trust ")) {
            trust_level = std::atoi(std::string(text.substr(6)).c_str());
        }
        if (text.starts_with("fun tricos ")) {
            fun_tricos = std::atoi(std::string(text.substr(11)).c_str());
        }
        if (text.starts_with("mission ")) {
            const std::string_view scene = text.substr(8);
            const size_t space = scene.find(' ');
            const bool helper = scene.starts_with("_") || space == std::string_view::npos ||
                                scene.substr(space + 1).starts_with("sub_");
            if (!helper) {
                TlgStats::SetScene(scene);
                // Test injection (debug, 2026-11-19): TLG_LUA_INJECT=<file> runs that Lua file once, when the first scene whose name contains
                // TLG_LUA_INJECT_SCENE (any scene when unset) is entered: lets a headless run drive a scripted event (e.g. the shield flashback).
                if (const char* inject = std::getenv("TLG_LUA_INJECT"); inject && *inject) {
                    static bool injected = false;
                    const char* want = std::getenv("TLG_LUA_INJECT_SCENE");
                    if (!injected && (!want || !*want || scene.find(want) != std::string_view::npos)) {
                        injected = true;
                        if (FILE* f = std::fopen(inject, "rb")) {
                            std::string code;
                            char buf[4096];
                            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) code.append(buf, n);
                            std::fclose(f);
                            std::printf("Fun: lua inject %s (%zu bytes) at scene %.*s\n", inject, code.size(), int(scene.size()), scene.data());
                            FunQueue(code);
                        } else {
                            std::printf("Fun: lua inject %s: cannot open\n", inject);
                        }
                    }
                }
                // Tricopilot for a whole run (the launcher's benchmark): every new scene gets its
                // own Trico and the game's own camera back, so arm the pilot again at each one.
                // The title screen counts as a scene too, so a run that warps (TLG_START_POINT)
                // first arms there and then again in the scene it lands in, which is the one that
                // matters. Arming is cheap: the pilot's tick waits for Trico and then starts him.
                if (GripWanted()) {
                    static std::string grip_for;
                    if (grip_for != scene) { grip_for = scene; FunQueue(std::string(GripLua)); if (GripAutoWanted()) { const char* cyc = std::getenv("TLG_GRIP_CYCLE"); const char* jmp = std::getenv("TLG_GRIP_JUMP"); FunQueue(std::string("_TLG_GCYCLE=") + (cyc && *cyc ? cyc : "nil") + " _TLG_GJUMP=" + (jmp && *jmp ? jmp : "nil") + (std::getenv("TLG_NO_TRICO_CAM") ? " _TLG_NOCAM=true" : "") + (std::getenv("TLG_GRIP_PASSIVE") ? " _TLG_GPASS=true" : "") + (std::getenv("TLG_GRIP_REPLAY") ? " _TLG_GREPLAY=true" : "") + " _TLG_GSPOT=" + (std::getenv("TLG_GRIP_SPOT") ? std::string("{") + std::getenv("TLG_GRIP_SPOT") + "}" : std::string("nil")) + " " + std::string(GripAutoLua)); } }
                }
                if (JogTrapMode() != 0) {
                    static std::string jog_for;
                    if (jog_for != scene) { jog_for = scene; FunQueue(std::string(JogTrapMode() == 2 ? "_TLG_JOGTEST=true\n" : "_TLG_JOGTEST=nil\n") + std::string(JogTrapLua)); }
                }
                if (PilotWanted()) {
                    static std::string armed_for;
                    if (armed_for != scene) {
                        armed_for = scene;
                        TlgFun::Tricopilot(true);
                    }
                }
                // The credits (s18_Ending *_Ending_StaffRoll*) hitch at every cut above 30 FPS,
                // the rate the PS4 game runs them at. The next real scene ends the lock.
                // TLG_CREDITS_FPS=30|60|unlocked (benchmarks) wins over tlg.ini credits_fps.
                // Old renderer only: the new engine (TLG_VKB=1) plays the credits without those
                // hitches, so there they run unlocked unless TLG_CREDITS_FPS asks for a cap.
                static const char* credits_env = std::getenv("TLG_CREDITS_FPS");
                static const bool credits_vkb = [] { const char* e = std::getenv("TLG_VKB"); return e && e[0] == '1'; }();
                const std::uint32_t credits_fps =
                    !credits_env ? (credits_vkb ? 0u : std::uint32_t(TlgSettings::Get().credits_fps.load()))
                    : std::strcmp(credits_env, "unlocked") == 0 ? 0u
                    : std::strcmp(credits_env, "60") == 0      ? 60u
                                                                : 30u;
                const bool credits = scene.starts_with("s18_Ending ") &&
                                     scene.find("_Ending_StaffRoll") != std::string_view::npos;
                // The slow motion spans mission scenes; only leaving the stage ends it.
                if (!scene.starts_with("s06_FallingBridge ") && !scene.starts_with("s10_Pit ")) {
                    slowmo = false;
                    tlg_slowmo_game_step = 0;
                }
                if (!scene.starts_with("s14_CondorClash ")) {
                    column = false;
                }
                TlgSettings::Get().credits_fps_lock = credits ? credits_fps : (slowmo || column) ? 30u : 0u;
            }
        }
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGKBM ")) { // a hint's keyboard picture slot (issue #136)
        static std::string chunk; // game thread only
        chunk = TlgKeycaps::SlotLua(std::string_view(buffer + 9, size - 9));
        return original(L, options, chunk.data(), chunk.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGVAL ")) {
        TlgLab::Report(std::string_view(buffer + 9, size - 9));
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGPAD")) { // photo camera sticks, every frame (PhotoPadChunk)
        static std::string pad; // game thread only
        pad = TlgFun::PhotoPadChunk();
        return original(L, options, pad.data(), pad.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGPAUSE")) {
        const bool open = size > 10 && buffer[10] == '1';
        TlgOverlay::SetPauseMenu(open);
        if (!open && door_pause_ending) {
            door_pause_ending = false;
            tlg_door_menu_gone();
        }
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGGUIDE")) { // PauseMenuUI.PressPauseButton
        if (size > 10 && buffer[10] >= '0' && buffer[10] <= '9') {
            TlgSettings::Get().guide_progress = buffer[10] - '0';
        }
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGDOOR")) { // PauseMenuUI.Update, every frame
        if (tlg_door_end_pause) {
            tlg_door_end_pause = 0;
            door_pause_ending = true;
            static constexpr std::string_view End = "PauseMenuUI.isEndPauseRequest = true";
            return original(L, options, End.data(), End.size(), name);
        }
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGLOADING")) {
        static int loads = 0; // game thread only
        const std::string what{buffer + 12, size > 12 ? size - 12 : 0};
        std::printf("Shader prebuild: stage load%s%s\n", what.c_str(),
                    loads == 0 ? " (first of the session: no wait)" : "");
        Core::Vkb::Prebuild::StageLoad(what.c_str(), loads == 0); // no-op unless the new engine's pre-build is on
        if (loads++ != 0) {
            Vulkan::ShaderRecipe::WaitImport("stage load");
        }
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGLOADED")) {
        TlgSettings::Get().stage_loaded = true;
        return original(L, options, Empty.data(), Empty.size(), name);
    }
    if (StartsWith(buffer, size, "--TLGSET")) {
        // "--TLGSET new": the tick has no function yet (first tick, or a new Lua state).
        static std::string sent; // game thread only
        std::string code = SetChunk();
        if (code == sent && size == 8) return original(L, options, Empty.data(), Empty.size(), name);
        sent = std::move(code);
        return original(L, options, sent.data(), sent.size(), name);
    }
    Dump(buffer, size, name);
    static constexpr std::string_view Marker = "function RegisterTick(";
    std::string patched(buffer, size);
    bool changed = false;
    if (patched.find(Marker) != std::string::npos) {
        patched += Bootstrap;
        std::printf("Lua: settings tick added to %s\n", name ? name : "?");
        changed = true;
    }
    if (name && CutHints(patched, name)) {
        changed = true;
    }
    if (name && GameEdits(patched, name)) {
        std::printf("Lua: edited %s\n", name);
        changed = true;
    }
    std::fflush(stdout);
    return changed ? original(L, options, patched.data(), patched.size(), name)
                   : original(L, options, buffer, size, name);
}


namespace TlgFun {
void Jump(const char* stage, const char* area) {
    BackupSaves("jump"); // a jump moves the story; the game saves at its next checkpoint
    trico_size = 1.0f; // the new stage's Trico has his normal size
    free_cam = false;  // and the game's own camera
    if (photo) PhotoMode(false); // unfreeze first, or the new stage would start paused
    // As the QA menu does: _TLGQA_UNLOAD makes StartStage unload the current stage first
    // (GameEdits, GameSetupTbl.lua).
    std::printf("Fun: jump to %s %s\n", stage, area);
    FunQueue(std::string("L('fun jump ") + stage + " " + area + "')\n"
             "if SpellSystem and SpellSystem:IsPlay() then SpellSystem:Exit() end\n"
             "_TLGQA_UNLOAD=true GameSetupTbl:StartStage('" + stage + "','" + area + "')");
    fun_tricos = 0;
    disco = false;
    eye_custom = false;
    // The new stage's Trico is a new one and the camera is the game's again: arm Tricopilot afresh
    // when it was on, so he keeps driving after the jump instead of standing still with a dead tick.
    if (pilot) Tricopilot(true);
}

void AddTrico() {
    char code[1024];
    std::snprintf(code, sizeof(code),
                  "%.*s"
                  "local n=FunCount()\n"
                  "if n>=%d then L('fun tricos '..n) return end\n"
                  "local p=FindObject('Player').worldPosition\n"
                  "local a=n*math.pi/4\n"
                  "local pos=string.format('%%f %%f %%f',p.X+7*math.cos(a),p.Y+1,p.Z+7*math.sin(a))\n"
                  "local io=CharacterMngr.CreateParam.New() io.addNumberToName=true\n"
                  "CharacterMngr:CreateCondor(pos,nil,io)\n"
                  // CreateCondor makes every new Trico the game's main one (SetTrico): point it back.
                  "if CharacterMngr.condors.Condor then CharacterMngr:SetTrico(CharacterMngr.condors.Condor) end\n"
                  "L('fun tricos '..(n+1))",
                  static_cast<int>(FunCount.size()), FunCount.data(), MaxTricos);
    FunQueue(code);
}

// The game's own enemy (armoured) Trico, as the developers' test menu and the tower stage make it
// (CharacterMngr:CreateEnemyCondor; looks 1 and 2 = condorS_model_verA/B). It is made asleep
// (defaultSuspend), yet in play it moved about (user, 2026-11-04). Tested live on the terrace: 3 at once, removed fine.
void AddEnemyTrico() {
    char code[1024];
    std::snprintf(code, sizeof(code),
                  "%.*s"
                  "local n=FunCount()\n"
                  "if n>=%d then L('fun tricos '..n) return end\n"
                  "local p=FindObject('Player').worldPosition\n"
                  "local a=n*math.pi/4+math.pi/8\n"
                  "local pos=string.format('%%f %%f %%f',p.X+10*math.cos(a),p.Y+1,p.Z+10*math.sin(a))\n"
                  "CharacterMngr:CreateEnemyCondor(pos,nil,math.random(1,2))\n"
                  "if CharacterMngr.condors.Condor then CharacterMngr:SetTrico(CharacterMngr.condors.Condor) end\n"
                  "L('fun tricos '..(n+1))",
                  static_cast<int>(FunCount.size()), FunCount.data(), MaxTricos);
    FunQueue(code);
}

// The game's own delete (CharacterMngr:DeleteCondor queues it for its next tick); tested live
// 2026-11-04 on the terrace with 3 extra Tricos. The story's Trico (Condor) and Arico stay.
void RemoveTricos() {
    FunQueue("local M=CharacterMngr local gone={}\n"
             "for name,c in pairs(M.condors) do if string.match(tostring(name),'^Condor%d%d$') then "
             "M:DeleteCondor(c) gone[#gone+1]=name end end\n"
             "for _,name in ipairs(gone) do M.condors[name]=nil end\n"
             // Enemy Tricos sit in M.condors and/or M.characters (seen live): delete each one once.
             "local done={} for _,t in ipairs({M.condors,M.characters or {}}) do for name,c in pairs(t) do "
             "if string.match(tostring(name),'^EnemyCondor%d%d$') and not done[name] then done[name]=true "
             "pcall(function() M:DeleteCondor(c) end) end end end\n"
             "if M.condors.Condor then M:SetTrico(M.condors.Condor) end\n"
             "L('fun tricos 0')");
}

// One action at a time (_TLG_ACT, a coroutine on the game's tick; a new pick stops the last one).
// The way of the live check of 2026-11-15 (all 60 moves, s04 _110_WatersideGarden_001):
//  - Poses: sit_end never gets him up from sitting, the reset does (c_boot, then c_stand the next
//    frame). Sit: sit, then ext_c_sit_loop. Lie: from that sit loop lie_down, then ext_c_lie_down.
//    Excited: stand_to_excite_stand. Photo: EX_photo, then its loop. Sitting and playing: sit_plays,
//    then ext_c_sit_plays_loop.
//  - His loops end about one frame after they start, so the next command goes out in the same frame
//    (upto() returns in the frame it sees the loop, no yield before the send).
//  - The move counts as started when its key shows in his animation or in his animation layers
//    (playingAdditiveAnimList: the small moves, a sneeze or a wink, play there).
//  - Some moves the game itself sends every frame (hold): Excited head shake, Sit and peck.
//  - Not started within 2.5 s: reset him and try once more (11 of the 60 needed that), never in a
//    story event, a jump or a climb (control mode EVENT, JUMP, COLUMN).
// Waits are in game seconds (currentInfo.dt; os.time does not move inside a tick).
// ActHead: the helpers; then ActLua (every move) or CatLua (Foxtail play). A new pick also takes
// away a foxtail toy that only came for Play like a cat.
constexpr std::string_view ActHead =
    "if _TLG_ACT then pcall(UnRegisterTick,_TLG_ACT) _TLG_ACT=nil end\n"
    "if _TLGFOXWANT=='play' then _TLGFOXWANT=nil pcall(_TLGFox,false) end\n"
    "local function ci() return Ai2.Utils.GetAIProps('Condor').currentInfo end\n"
    "local function dt() local ok,d=pcall(function() return ci().dt end) return (ok and type(d)=='number' and d>0 and d<1) and d or 1/60 end\n"
    "local function anim() local ok,a=pcall(function() return tostring(ci().mainPlayingAnim) end) return ok and a:lower() or '?' end\n"
    "local function adds() local ok,s=pcall(function() local t,o=ci().playingAdditiveAnimList,{} for i=1,#t do o[#o+1]=tostring(t[i]) end return table.concat(o,',') end) return ok and s:lower() or '' end\n"
    "local function cmd(c) pcall(function() Ai2.Utils.ReqCtrlCmd(ci().ai2Ext,'ControlCommand_C_'..c) end) end\n"
    "local function mode() local ok,m=pcall(function() return tostring(ci().controlMode) end) return ok and m or '?' end\n"
    "local function canreset() local m=mode() return m~='EVENT' and m~='JUMP' and m~='COLUMN' and m~='?' end\n"
    "local function upto(s,test) local t=0 while t<s do if test(anim()) then return true end t=t+dt() coroutine.yield() end return false end\n"
    "local function has(p) return function(a) return a:find(p,1,true)~=nil end end\n"
    "local function is(p) return function(a) return a==p end end\n"
    "local function seen() return anim():find(key,1,true) or adds():find(key,1,true) end\n"
    "local function getpose(p) local a=anim()\n"
    " if p=='stand' then if a=='c_stand' then return true end\n"
    "  if (a:find('sit',1,true) or a:find('lie',1,true)) and canreset() then cmd('Restart') if upto(1,is('c_stand')) then return true end end\n"
    "  cmd('stand') return upto(4,is('c_stand'))\n"
    " elseif p=='sit' then if a=='ext_c_sit_loop' then return true end\n"
    "  if not getpose('stand') then return false end cmd('sit') return upto(6,is('ext_c_sit_loop'))\n"
    " elseif p=='lie' then if a=='ext_c_lie_down' then return true end\n"
    "  if not getpose('sit') then return false end cmd('lie_down') return upto(8,is('ext_c_lie_down'))\n"
    " elseif p=='excite' then if not getpose('stand') then return false end\n"
    "  cmd('stand_to_excite_stand') return upto(3,has('excite_stand'))\n"
    " elseif p=='photo' then if a:find('photo_loop',1,true) then return true end\n"
    "  if not getpose('stand') then return false end cmd('EX_photo') return upto(8,has('photo_loop'))\n"
    " elseif p=='sitplay' then if a=='ext_c_sit_plays_loop' then return true end\n"
    "  if not getpose('sit') then return false end cmd('sit_plays') return upto(6,is('ext_c_sit_plays_loop')) end\n"
    " return true end\n";
constexpr std::string_view ActLua =
    "local function try(wait) if pose~='' and not getpose(pose) then return false end\n"
    " cmd(act) local t,hit=0,false\n"
    " if hold>0 then while t<hold do if seen() then hit=true end cmd(act) t=t+dt() coroutine.yield() end return hit end\n"
    " while t<wait do if seen() then return true end t=t+dt() coroutine.yield() end return false end\n"
    "local co=coroutine.create(function()\n"
    " if not pose then cmd(act) L('fun act '..act..' sent') return end\n"
    " if try(2.5) then L('fun act '..act..' ok') return end\n"
    " if not canreset() then L('fun act '..act..' did not play, no reset in mode '..mode()) return end\n"
    " cmd('Restart') upto(1,is('c_stand'))\n"
    " if try(6) then L('fun act '..act..' ok after reset') return end\n"
    " L('fun act '..act..' did not play (now '..anim()..')') end)\n"
    "_TLG_ACT=function() local ok,e=coroutine.resume(co) if not ok then L('fun act error: '..tostring(e)) end\n"
    " if coroutine.status(co)=='dead' then UnRegisterTick(_TLG_ACT) _TLG_ACT=nil end end\n"
    "RegisterTick(_TLG_ACT)\n";

// Foxtail play (tlg_foxtail_play): the developers' cut PlayToy act (intactcondor.lua PJT_CatToy), restored;
// worked out live 2026-11-23 on the terrace (s04 _090_GardenTerrace_001, user: "super"). Trico's own move
// is cat_toy (the plain Play like a cat button). With Mods > Foxtail toy on, the boy holds the
// toy 1 s before the move (unless the Foxtail button already gave it to him) and it goes 3 s after.
// Trico gets the command every frame until his cat_toy animation shows (1.5 s; else the reset and 3 s
// more, never in a story event, a jump or a climb), then 3 s more: sent for less he cancels halfway
// (cat_toy_cancel). 1 s into the move the boy claps his hands (his own B_gesture_instruct; set from
// Lua, because in photo mode the pad does not reach him), only when he stands free (not on Trico,
// not climbing, not in the air or in water).
constexpr std::string_view CatLua =
    "local boy\n"
    "local function boyfree() local ok,v=pcall(function() local P=Ai2.PlayerUtils return not P.IsParentCondor()\n"
    "  and not P.IsClimbObject() and not P.IsInTheAir() and not P.IsInWater() end) return ok and v end\n"
    "local function wait(s) local t=0 while t<s do t=t+dt() coroutine.yield() end end\n"
    "local function play(wait)\n"
    " local t=0 while t<wait do cmd(act) if seen() then break end t=t+dt() coroutine.yield() end\n"
    " if not seen() then return false end\n"
    " local h,clap=0,false\n"
    " while h<hold do cmd(act) h=h+dt()\n"
    "  if boy and not clap and h>=1 then clap=true pcall(MS.CondorCmnSetAnimationState,'Player','B_gesture_instruct') end\n"
    "  coroutine.yield() end\n"
    " return true end\n"
    "local function foxoff() if _TLGFOXWANT=='play' then _TLGFOXWANT=nil pcall(_TLGFox,false) end end\n"
    "local co=coroutine.create(function()\n"
    " boy=boyfree()\n"
    " if boy then pcall(MS.CondorCmnSetAnimationState,'Player','B_P_stand') end\n"
    " if _TLGFOXON and _TLGFOXWANT~='keep' then _TLGFOXWANT='play'\n"
    "  local ok,shown=pcall(_TLGFox,true) if ok and shown then wait(1) end end\n"
    " local ok,how=play(1.5),''\n"
    " if not ok and canreset() then cmd('Restart') upto(1,is('c_stand')) ok,how=play(3),' after reset' end\n"
    " if ok then local t=0 while t<4 and seen() do t=t+dt() coroutine.yield() end\n"
    "  if _TLGFOXWANT=='play' then wait(3) end L('fun act tlg_foxtail_play ok'..how)\n"
    " else L('fun act tlg_foxtail_play did not play (now '..anim()..', mode '..mode()..')') end\n"
    " foxoff() end)\n"
    "_TLG_ACT=function() local ok,e=coroutine.resume(co) if not ok then L('fun act error: '..tostring(e)) foxoff() end\n"
    " if coroutine.status(co)=='dead' then UnRegisterTick(_TLG_ACT) _TLG_ACT=nil end end\n"
    "RegisterTick(_TLG_ACT)\n";

// The Foxtail button: the boy holds the foxtail toy until it is pressed again (tlg_lua.cpp _TLGFox).
constexpr std::string_view FoxtailLua =
    "if not _TLGFOXON then L('fun act tlg_foxtail: Mods > Foxtail toy is off') return end\n"
    "if _TLGFOXWANT=='keep' then _TLGFOXWANT=nil _TLGFox(false) L('fun act tlg_foxtail off')\n"
    "else _TLGFOXWANT='keep' L('fun act tlg_foxtail '..(_TLGFox(true) and 'on' or 'not shown')) end\n";

// The tummy moves are no control commands: they run the game's own vomit code (ai2/condor/
// condorcommonactioneatable.lua). Gag: AddVomitIntr, the retch Trico does after eating barrels; he
// picks standing or sitting himself. Throw up: the block the developers commented out of
// AddSpitOutIntr ("sealed by order ... sealed again 20160726"); it plays c_throw_up_start/loop/end.
// Both tested live 2026-11-04 on the terrace (user: "it looked perfect").
constexpr std::string_view GagLua =
    "do local ok,e=pcall(function() local props=CharacterMngr.condors.Condor.aiInfo.props\n"
    "local work=props.currentInfo.work\n"
    "if not work.LoadVomitIntr then work.LoadVomitIntr=Load('game/ai/condor_interest/Volmit_intr') end\n"
    "Ai2.CommonScript.Condor.AddVomitIntr(props) L('fun act tlg_gag ok') end)\n"
    "if not ok then L('fun error: '..tostring(e)) end end\n";
constexpr std::string_view ThrowUpLua =
    "do local ok,e=pcall(function() local props=CharacterMngr.condors.Condor.aiInfo.props\n"
    "local work=props.currentInfo.work\n"
    "if not work.LoadSpitOutIntr then work.LoadSpitOutIntr=Load('game/ai/condor_interest/SpitOut_intr') end\n"
    "local intr=work.LoadSpitOutIntr Connect('_world',intr)\n"
    "SetWorldPosition(intr,tostring(FindObject('game/ai/condor_interest/Idling_locater').worldPosition))\n"
    "Ai2.CommonScript.Condor.AddIntrList(props,intr._object_name)\n"
    "Ai2.CommonScript.Condor.ControlGazeLevel(props,intr._object_name,'SubSpitOutIntr','subMax')\n"
    "L('fun act tlg_throw_up ok') end) if not ok then L('fun error: '..tostring(e)) end end\n";

void Act(const char* command) {
    const TlgFun::Action* action = nullptr;
    for (const auto& a : TlgFun::Actions) {
        if (a.command && std::string_view(a.command) == command) action = &a;
    }
    if (!action) return;
    std::printf("Fun: Trico action %s\n", command);
    if (std::string_view(command) == "tlg_gag") return FunQueue(std::string(GagLua));
    if (std::string_view(command) == "tlg_throw_up") return FunQueue(std::string(ThrowUpLua));
    if (std::string_view(command) == "tlg_foxtail") return FunQueue(std::string(FoxtailLua));
    // Foxtail play sends Trico's own cat_toy move (CatLua); every other move sends its own command.
    const bool foxtail_play = std::string_view(command) == "tlg_foxtail_play";
    const std::string act = foxtail_play ? "cat_toy" : command;
    std::string key(action->key ? action->key : command);
    for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    char hold[32];
    std::snprintf(hold, sizeof(hold), "%.2f", action->hold);
    FunQueue(std::string("local act,key,pose,hold='") + act + "','" + key + "'," +
             (action->pose ? std::string("'") + action->pose + "'" : std::string("nil")) + "," + hold + "\n" +
             std::string(ActHead) + std::string(foxtail_play ? CatLua : ActLua));
}

void CountTricos() {
    FunQueue(std::string(FunCount) + "L('fun tricos '..FunCount())");
}

int Tricos() {
    return fun_tricos;
}

int TrustLevel() {
    return trust_level;
}

// EyeColorRandomSet('START') saves the eye colours in work.eyeDemoRandom_Backup (which must exist)
// and 'END' puts them back; EyeColorRandom must then run every frame until the state is FINISHED.
// The game only runs it in s02/s13/s14 stage ticks, so our tick does it (tested live 2026-11-04,
// terrace s04 _090_GardenTerrace_001). The tick removes itself when Trico is gone (a stage change).
void Disco(bool on) {
    disco = on;
    if (!on) {
        FunQueue("Ai2.CommonScript.Condor.EyeColorRandomSet('END') L('fun disco off')");
        return;
    }
    FunQueue("local w=Ai2.Utils.GetAIProps('Condor').currentInfo.work\n"
             "w.eyeDemoRandom_Backup=w.eyeDemoRandom_Backup or {} w.eyeDemoRandom_cnt=0\n"
             "Ai2.CommonScript.Condor.EyeColorRandomSet('START')\n"
             "if not _TLG_DISCO then\n"
             "_TLG_DISCO=function() local ok,done=pcall(function() Ai2.CommonScript.Condor.EyeColorRandom(nil) "
             "return Ai2.Utils.GetAIProps('Condor').currentInfo.work.eyeDemoRandom=='TC_DEMO_FINISHED' end)\n"
             "if done or not ok then UnRegisterTick(_TLG_DISCO) _TLG_DISCO=nil end end\n"
             "RegisterTick(_TLG_DISCO) end\n"
             "L('fun disco on')");
}

bool DiscoOn() {
    return disco;
}

// The eye colours are Color values (R G B A intensity) per mood in ai2Ext.eyeControl, read as text
// "R G B A I" (tested live 2026-11-04). The first change saves them all as text in _TLG_EYE_ORIG,
// EyeNormal writes them back. A new stage builds a new eyeControl, so the saved colours go with a jump.
// What you see is eyeiris (the eye itself, black 0 0 0 at rest, glow 30 when excited) and tapetum (the
// shine); the light colours only tint the area around him. Iris 30 / tapetum 0.8: red + green seen live 2026-11-05.
constexpr std::string_view EyeLua =
    "local c=Ai2.Utils.GetAIProps('Condor').currentInfo.ai2Ext.eyeControl\n"
    "local sets={'defaultColor','exciteColor','lightColor','pulseColor','barrelColor','tapetumColor','chargeColor','manipulatedColor'}\n"
    "local function Each(f) for _,n in ipairs(sets) do local ok,s=pcall(function() return c[n] end) "
    "if ok and s then f(n,s) end end end\n"
    "local function Col(t) local v={} for x in tostring(t):gmatch('%S+') do v[#v+1]=tonumber(x) end "
    "return {R=v[1],G=v[2],B=v[3],A=v[4],I=v[5]} end\n"
    "if _TLG_EYE_OF~=c then _TLG_EYE_OF=c _TLG_EYE_ORIG={} Each(function(n,s) "
    "_TLG_EYE_ORIG[n]={tostring(s.pointLightColor),tostring(s.spotLightColor),tostring(s.eyeiris),tostring(s.tapetum)} end) end\n";

void EyeColour(int r, int g, int b) {
    eye_custom = true;
    char code[512];
    std::snprintf(code, sizeof(code),
                  "Each(function(n,s) for _,k in ipairs({'pointLightColor','spotLightColor'}) do local o=Col(s[k]) "
                  "s[k]={%d,%d,%d,o.A,o.I} end s.eyeiris={%d,%d,%d,255,30} s.tapetum={%d,%d,%d,255,0.8} end) "
                  "L('fun eyes %d %d %d')",
                  r, g, b, r, g, b, r, g, b, r, g, b);
    std::lock_guard lock(fun_mutex);
    eye_pending = "\ndo local ok,e=pcall(function()\n" + std::string(EyeLua) + code +
                  "\nend) if not ok then L('fun error: '..tostring(e)) end end\n";
}

// The story Trico's own scale (OBJ.Condor.scale, "x y z w", normally "1 1 1 1"): the whole of him
// grows or shrinks, tested live 2026-11-04 at 0.5 and 1.5 (s04 terrace area). A new stage or jump
// builds a new Trico at normal size.
void Size(float scale) {
    trico_size = scale;
    char code[200];
    std::snprintf(code, sizeof(code),
                  "\ndo local ok,e=pcall(function() OBJ.Condor.scale='%.3f %.3f %.3f 1' L('fun size %.2f') end) "
                  "if not ok then L('fun error: '..tostring(e)) end end\n",
                  scale, scale, scale, scale);
    std::lock_guard lock(fun_mutex);
    size_pending = code;
}

float SizeNow() {
    return trico_size;
}

// The game's own debug camera (CameraManager_ToggleDebugMove, camera/cameramanager.lua): it flips
// between the fixed camera and the normal game camera. We only flip when the state differs from the
// wish, so pressing twice does no harm. Tested live 2026-11-04 (s04 terrace area).
void FreeCamera(bool on) {
    free_cam = on;
    std::lock_guard lock(fun_mutex);
    cam_pending = on
        ? "\ndo local ok,e=pcall(function() if not FixCamera:IsActive() then CameraManager_ToggleDebugMove(0) end "
          "L('fun free camera on '..tostring(FixCamera:IsActive())) end) if not ok then L('fun error: '..tostring(e)) end end\n"
        : "\ndo local ok,e=pcall(function() if FixCamera:IsActive() then CameraManager_ToggleDebugMove(0) end "
          "L('fun free camera off '..tostring(FixCamera:IsActive())) end) if not ok then L('fun error: '..tostring(e)) end end\n";
}

bool FreeCameraOn() {
    return free_cam;
}

// Photo mode (tlg_fun.h). Our own fly camera: the developers' editor camera (_default_camera,
// the one their PC editor flies with WASD), placed where the game camera was and moved by our tick
// from the pad: left stick flies in the look direction, right stick looks around, L2/R2 down/up,
// R1 fast, L1 slow (defaults: the buttons are settings, tlg.ini pad_photo_*; tlg_overlay.cpp reads
// them and sends the held state through PhotoPad, so the tick reads p.up/dn/fast/slow/inv, no
// fixed PadButton). The engine's FixCamera (the Free camera above) could not turn and kept the boy
// as its target (user test 2026-11-14). The editor camera does not read the pad itself.
// Angles are degrees (the game's scripts compare ToEuler() values with 90 and 180), X = pitch,
// Y = yaw. Moves set the camera position directly in world space (EntityMove went
// through something tied to the boy: directions swapped with his facing, user 2026-11-14), on world axes, turned by our yaw (forward = -Z at yaw 0). Flipping the yaw turn made it worse (user 2026-11-14);
// the tick logs yaw, the camera's own angles and the real move per tick to find the rule, as their
// keyboard camera does (camera/camerasetup.lua DbgCamConfig).
// The world is frozen as before. Ticks keep running during the game's pause (the developers' QA
// menu relies on the same), so our camera and leaving both work while paused.
// Freeze world on / off (PhotoWorldToggle) lets the world run under the photo camera, or freezes it
// again. While frozen, the tick freezes again when something else let the world run: the game's
// pause menu resumes the game when it closes (user 2026-11-16), so it checks every 30 ticks.
// _TLG_PHOTO remembers what we changed, so leaving undoes only that: a pause we did not make
// (the pause menu) stays. Always the game's pause: the old "Stop time" (game speed 0.001) is gone.
// The first test (2026-11-14) logged paused=false right after "trico pause" and the boy kept
// moving; the tick logs the pause state again 30 frames in, to see whether it took later.
constexpr std::string_view PhotoOnLua =
    "if not _TLG_PHOTO then local P={} _TLG_PHOTO=P\n"
    " local w=FindObject('_world') local src=w.activeCamera\n"
    " local pos=Vector(src.worldPosition) local rot=Vector(src.worldRotation:ToEuler())\n"
    " P.from=tostring(src:GetName())\n"
    " CameraManager:SetActiveCamera('default')\n"
    " P.name='_default_camera' local cam=FindObject(P.name)\n"
    " P.x,P.y,P.z=pos.X,pos.Y,pos.Z cam.position=pos P.pitch=rot.X P.yaw=rot.Y cam.rotation=Vector(P.pitch,P.yaw,0)\n"
    " P.frozen=true P.try=0\n"
    " P.freeze=function(p) if not TricoGame_IsGamePause() then luaCommand('trico pause') p.paused=true end end\n"
    " P.thaw=function(p) if p.paused then luaCommand('trico resume') p.paused=nil end end\n"
    " P.ls=loadstring or load\n"
    " P.n=0 P:freeze()\n"
    " P.tick=function(dt,edt)\n"
    "  local p=_TLG_PHOTO if not p or p.dead then return end\n"
    "  local ok,e=pcall(function()\n"
    "   local t=edt if type(t)~='number' or t<=0 or t>0.25 then t=1/60 end\n"
    "   p.n=p.n+1\n"
    "   if p.frozen and p.n>=p.try then p.try=p.n+30\n"
    "    if not TricoGame_IsGamePause() then p:freeze() L('fun photo re-freeze') end end\n"
    "   if p.n==30 then L('fun photo tick dt='..tostring(dt)..' edt='..tostring(edt)..' paused='"
    "..tostring(TricoGame_IsGamePause())..' speed='..tostring(MS.GetGameSpeed())..' cam='"
    "..tostring(w.activeCamera:GetName())) end\n"
    "   local c=FindObject(p.name) if not c then return end\n"
    "   local f=p.ls('--TLGPAD') local sx,sy,sz,sw=0,0,0,0 if f then sx,sy,sz,sw=f() end\n"
    "   local function dz(v) if type(v)~='number' or math.abs(v)<0.15 then return 0 end return v end\n"
    "   local lx,ly,rx,ry=dz(sx),dz(sy),dz(sz),dz(sw)\n"
    "   if not p.said and (math.abs(ly)>0.8 or math.abs(ry)>0.8) then p.said=true "
    "L('fun photo stick ly='..tostring(ly)..' ry='..tostring(ry)) end\n"
    "   local sp=3 if p.fast then sp=12 elseif p.slow then sp=0.6 end\n"
    "   p.yaw=p.yaw-rx*100*t\n"
    "   local iy=1 if p.inv then iy=-1 end\n"
    "   p.pitch=math.max(-85,math.min(85,p.pitch-iy*ry*70*t))\n"
    "   c.rotation=Vector(p.pitch,p.yaw,0)\n"
    "   local d=sp*t\n"
    "   if lx~=0 or ly~=0 then local y=math.rad(p.yaw) local cy,sy=math.cos(y),math.sin(y)\n"
    "    p.x=p.x+(lx*cy-ly*sy)*d p.z=p.z+(-ly*cy-lx*sy)*d end\n"
    "   local q=Vector(c.worldPosition) local e=Vector(c.worldRotation:ToEuler())\n"
    "   if p.lq and (p.logs or 0)<40 and p.n%15==0 and (lx~=0 or ly~=0) then p.logs=(p.logs or 0)+1 "
    "L('fun photo move yaw='..tostring(p.yaw)..' euler='..tostring(e.X)..','..tostring(e.Y)..','..tostring(e.Z)..' lx='..tostring(lx)..' ly='..tostring(ly)..' dx='..tostring(q.X-p.lq.X)..' dz='..tostring(q.Z-p.lq.Z)) end\n"
    "   p.lq=q\n"
    "   local up=0 if p.up then up=up+1 end if p.dn then up=up-1 end\n"
    "   p.y=p.y+up*d c.position=Vector(p.x,p.y,p.z)\n"
    "  end)\n"
    "  if not ok then p.dead=true L('fun photo tick error: '..tostring(e)) end\n"
    " end\n"
    " RegisterTick(P.tick)\n"
    " L('fun photo on from='..P.from..' cam='..tostring(w.activeCamera:GetName())..' paused='"
    "..tostring(TricoGame_IsGamePause())..' speed='..tostring(MS.GetGameSpeed()))\n"
    "end\n";
constexpr std::string_view PhotoOffLua =
    "if _TLG_PHOTO then local p=_TLG_PHOTO _TLG_PHOTO=nil\n"
    " if p.tick then pcall(UnRegisterTick,p.tick) end\n"
    " if p.paused then luaCommand('trico resume') end\n"
    " GameCamera:ToActive()\n"
    " L('fun photo off')\n"
    "end\n";

void PhotoMode(bool on) {
    photo = on;
    photo_frozen = true;
    photo_sticks_boy = false;
    std::printf("Fun: photo mode %s\n", on ? "on" : "off");
    std::string code(on ? PhotoOnLua : PhotoOffLua);
    if (!on) free_cam = false; // leaving gives the normal camera back, whatever was on before
    FunQueue("\ndo local ok,e=pcall(function()\n" + code +
             "end) if not ok then L('fun error: '..tostring(e)) end end\n");
}

void PhotoPad(bool up, bool down, bool fast, bool slow, bool invert_y) {
    const auto b = [](bool v) { return v ? "true" : "false"; };
    FunQueue(std::string("local p=_TLG_PHOTO if p then p.up=") + b(up) + " p.dn=" + b(down) + " p.fast=" + b(fast) +
             " p.slow=" + b(slow) + " p.inv=" + b(invert_y) + " end");
}

bool PhotoModeOn() {
    return photo;
}

void PhotoWorldToggle() {
    if (!photo) return;
    photo_frozen = !photo_frozen;
    std::printf("Fun: photo mode world %s\n", photo_frozen ? "frozen" : "running");
    // Frozen, the boy cannot move: the sticks go back to the camera (the switch to the boy is
    // blocked while frozen, see PhotoPadSync).
    if (photo_frozen && photo_sticks_boy.exchange(false)) {
        std::printf("Fun: photo mode sticks on the camera (world frozen)\n");
    }
    FunQueue(std::string("local p=_TLG_PHOTO if p then p.frozen=") + (photo_frozen ? "true p:freeze()" : "false p:thaw()") +
             " L('fun photo world frozen='..tostring(p.frozen)) end");
}

bool PhotoWorldFrozen() {
    return photo_frozen;
}

void PhotoSticksToggle() {
    if (!photo) return;
    photo_sticks_boy = !photo_sticks_boy;
    std::printf("Fun: photo mode sticks on the %s\n", photo_sticks_boy ? "boy" : "camera");
}

bool PhotoSticksBoy() {
    return photo_sticks_boy;
}

bool PhotoTakesPad(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry) {
    photo_sticks = uint32_t(lx) | uint32_t(ly) << 8 | uint32_t(rx) << 16 | uint32_t(ry) << 24;
    return photo && !photo_sticks_boy && !TlgOverlay::PauseMenuOpen();
}

std::string PhotoPadChunk() {
    if (!photo || photo_sticks_boy || TlgOverlay::PauseMenuOpen()) return "return 0,0,0,0";
    const uint32_t v = photo_sticks;
    // 0 = left / up on the PS4 pad; the camera wants up = +, like the game's Input.pad1.
    const auto axis = [](uint32_t b, bool flip) {
        const float f = std::clamp((float(b & 0xff) - 128.0f) / 127.0f, -1.0f, 1.0f);
        return flip ? -f : f;
    };
    char line[96];
    std::snprintf(line, sizeof(line), "return %.3f,%.3f,%.3f,%.3f", axis(v, false), axis(v >> 8, true),
                  axis(v >> 16, false), axis(v >> 24, true));
    return line;
}

// Tricopilot: the developers' own self-driving Trico (game/scripts/ai2/condor/
// condordebugautotrico.lua, shipped as plain Lua in the retail data). autoTrico(true) attaches their
// helper volumes, sets work.AutoTorico and hands the camera to their chase preset. Two things are
// needed on top of that call, both found 2026-11-05:
//  - DEBUG_AUTO_TRICO: the per-tick driver (Ai2.Condor.Scripts.AutoTorico_main, condorscripttick.lua
//    line 184) only runs when that global is true, and the script forces it false outside their
//    editor ("if not Engine.editor then DEBUG_AUTO_TRICO = false end"). We set it true ourselves.
//  - Waiting for Trico: right after a load his AI props do not exist yet, so our tick keeps trying
//    until they do (up to a minute) and only then switches him on. That is also what makes the
//    launcher's benchmark work, where every scene starts with a load.
// The camera for the chosen preset. The three TricoAutoRunTest_* names are the only presets this
// tool has (condordebugautotrico.lua, condorcommonvolumeevent.lua:2239); a name the engine does not
// know is ignored silently, it cannot break anything. Nothing re-forces the camera afterwards: the
// per-tick block that would (line 1236) is gated on work.AutoTorico_AutoCam, which nothing ever
// sets. So whatever we set here stays until Trico is switched off or the stage changes.
std::string PilotCamLua(TlgFun::PilotCam cam) {
    if (cam == TlgFun::PilotCam::Game)
        return "pcall(function() CameraManager:SetActiveCamera('default') GameCamera:FixParam() end)\n";
    const char* preset = cam == TlgFun::PilotCam::Near     ? "TricoAutoRunTest_near"
                         : cam == TlgFun::PilotCam::Far    ? "TricoAutoRunTest_far"
                                                           : "TricoAutoRunTest_middle";
    return std::string("pcall(function() CameraManager:SetActiveCamera('game') GameCamera:FixParam('") +
           preset + "') end)\n";
}

constexpr std::string_view PilotOnLua =
    "DEBUG_AUTO_TRICO=true\n"
    "if _TLG_PILOT then pcall(UnRegisterTick,_TLG_PILOT) _TLG_PILOT=nil end\n"
    "local tries=0\n"
    "_TLG_PILOT=function() tries=tries+1\n"
    " local ok,ready=pcall(function() local p=Ai2.Utils.GetAIProps('Condor')\n"
    "  return p and p.currentInfo and p.currentInfo.work~=nil end)\n"
    " if ok and ready then UnRegisterTick(_TLG_PILOT) _TLG_PILOT=nil\n"
    "  local started,e=pcall(autoTrico,true)\n"
    "  if started then %CAM% end\n"
    "  L('fun tricopilot on '..tostring(started)..' after '..tries..' ticks'..(started and '' or ' '..tostring(e)))\n"
    " elseif tries>3600 then UnRegisterTick(_TLG_PILOT) _TLG_PILOT=nil\n"
    "  L('fun tricopilot: no Trico in this scene') end end\n"
    "RegisterTick(_TLG_PILOT)\n"
    "L('fun tricopilot armed')\n";
constexpr std::string_view PilotOffLua =
    "if _TLG_PILOT then pcall(UnRegisterTick,_TLG_PILOT) _TLG_PILOT=nil end\n"
    "pcall(autoTrico,false)\n"
    "DEBUG_AUTO_TRICO=false\n"
    // autoTrico(false) gives the camera back itself; do it again in case it never got as far as on.
    "pcall(function() CameraManager:SetActiveCamera('default') GameCamera:FixParam() end)\n"
    "L('fun tricopilot off')\n";

void Tricopilot(bool on) {
    pilot = on;
    std::printf("Fun: Tricopilot %s\n", on ? "on" : "off");
    if (!on) {
        FunQueue(std::string(PilotOffLua));
        return;
    }
    std::string code(PilotOnLua);
    const std::string mark = "%CAM%";
    code.replace(code.find(mark), mark.size(), PilotCamLua(pilot_cam.load()));
    FunQueue(code);
}

bool TricopilotOn() {
    return pilot;
}

void TricopilotCamera(TlgFun::PilotCam cam) {
    pilot_cam = cam;
    std::printf("Fun: Tricopilot camera %s\n", TlgFun::PilotCamKeys[int(cam)]);
    // While he drives, switch over right away; otherwise the next start picks it up.
    if (pilot) FunQueue(PilotCamLua(cam));
}

TlgFun::PilotCam TricopilotCamera() {
    return pilot_cam.load();
}

void EyeNormal() {
    eye_custom = false;
    std::lock_guard lock(fun_mutex);
    eye_pending = "\ndo local ok,e=pcall(function()\n" + std::string(EyeLua) +
                  "Each(function(n,s) local o=_TLG_EYE_ORIG[n] if o then local p,q=Col(o[1]),Col(o[2]) "
                  "s.pointLightColor={p.R,p.G,p.B,p.A,p.I} s.spotLightColor={q.R,q.G,q.B,q.A,q.I} "
                  "if o[3] then local a,b=Col(o[3]),Col(o[4]) s.eyeiris={a.R,a.G,a.B,a.A,a.I} s.tapetum={b.R,b.G,b.B,b.A,b.I} end end end) "
                  "L('fun eyes normal')\nend) if not ok then L('fun error: '..tostring(e)) end end\n";
}

bool EyeCustom() {
    return eye_custom;
}
} // namespace TlgFun

namespace TlgFun {
void ToggleQaMenu() {
    if (!TlgSettings::Get().level_select) return;
    FunQueue("if _TLGQA_TOGGLE then _TLGQA_TOGGLE() end");
}
} // namespace TlgFun

namespace TlgQuit {
namespace {
std::atomic<bool> requested{false};
// Waits for a running load (a quit then would break it); the game's quit runs its exit callbacks.
constexpr const char* QuitLua =
    "L('quit requested')\n"
    "if _TLGQUIT then pcall(UnRegisterTick,_TLGQUIT) end\n"
    "_TLGQUIT=function() local ok,ld=pcall(Loading) if ok and ld then return end\n"
    // What the game's exit list saves (gameflag.lua), done here so it does not depend on the
    // engine reaching that list before the process ends.
    "  pcall(UnRegisterTick,_TLGQUIT) local c=pcall(SaveConfig) local p=pcall(SavePerpetual)\n"
    "  L('quit: config saved '..tostring(c)..', perpetual saved '..tostring(p)) luaCommand('quit') end\n"
    "RegisterTick(_TLGQUIT)";
// The settings tick runs every 15 frames and a load can take a while: after this the window closes anyway.
constexpr auto Fallback = std::chrono::seconds(10);
// std::_Exit hangs on Windows once the game is shutting down; end the process directly.
[[noreturn]] void TlgQuitHard() {
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#endif
    std::_Exit(0);
}
} // namespace

bool Requested() { return requested.load(); }

void Request(const char* why) {
    if (requested.exchange(true)) return;
    std::printf("Quit: requested (%s)\n", why);
    std::fflush(stdout);
    FunQueue(QuitLua);
    std::thread([] {
        std::this_thread::sleep_for(Fallback);
        std::printf("Quit: the game did not finish in %d s, closing\n", int(Fallback.count()));
        std::fflush(stdout);
        tlggpu_flush_cache();
        std::fflush(NULL);
        TlgQuitHard();
    }).detach();
}
} // namespace TlgQuit

extern "C" int tlggpu_quit_requested(void) { return TlgQuit::Requested() ? 1 : 0; }
// The Quit row of the pause menu (src/probe.c, issue #164): Yes on its ask.
extern "C" void tlg_pause_quit_request(void) { TlgQuit::Request("pause menu"); }
