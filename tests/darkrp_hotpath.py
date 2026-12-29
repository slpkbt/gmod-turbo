"""Exercise the exact embedded scripts. Requires lupa with LuaJIT 2.1."""
import ast
import re
from pathlib import Path
from lupa.luajit21 import LuaRuntime

source = (Path(__file__).resolve().parents[1] / "src/engine_patch.cpp").read_text(encoding="utf8")


def script(name):
    chunk = source.split("const char* " + name + " =", 1)[1].split('";', 1)[0] + '"'
    return "".join(ast.literal_eval(s) for s in re.findall(r'"(?:[^"\\]|\\.)*"', chunk))


lua = LuaRuntime()
lua.execute("""
calls, timers, frame = 0, 0, 1
function FrameNumber() return frame end
function SysTime() timers = timers + 1 return timers * .005 end
hook = {Add=function(k, id, fn) hook[k] = fn end, Remove=function() end}
function hook.Call(ev,gm,...) calls=calls+1 return select('#',...),... end
""")
assert lua.execute(script("kSpawnExtrasScript")) == "1"
lua.execute("""
for i=1,10000 do assert(hook.Call('HUDShouldDraw',nil,'a')==1) end
assert(timers==0 and calls==10000)
assert(select('#',hook.Call('Other',nil))==1)
assert(select('#',hook.Call('Think',nil,1,nil,3,4,5,6,7,nil))==9)
assert(timers==2 and __gt_spk_take():find('Think'))
frame=frame+5
assert(__gt_frame_cost():find("Think=1.000",1,true))
frame=frame+5
assert(__gt_frame_cost():find("no observed calls",1,true))
local n=calls
hook.Call('PreDrawOpaqueRenderables',nil,false,true)
assert(calls==n)
hook.Call('PreDrawOpaqueRenderables',nil,false)
assert(calls==n+1)
__gt_skysk=false
hook.Call('PreDrawOpaqueRenderables',nil,false,true)
assert(calls==n+2)
""")

lua.execute("""
local orig=function(...) return ... end
local events={Think={one=orig,two=orig,three=orig},Other={ignored=orig}}
hook.GetTable=function() return events end
timer={Simple=function(n,fn) cleanup=fn end}
frame=frame+100
__gt_frame_cost()
frame=frame+100
__gt_frame_cost()
assert(cleanup and events.Think.one~=orig and events.Other.ignored==orig)
assert(select('#',events.Think.one(1,nil,3,nil,5,nil,7,nil))==8)
local replacement=function() return 1 end
events.Think.two=replacement
events.Think.three=nil
frame=frame+100
assert(__gt_frame_cost():find('Think/one=',1,true))
cleanup()
assert(events.Think.one==orig and events.Think.two==replacement and not events.Think.three)
""")

for preallocate in (False, True):
    lua = LuaRuntime()
    lua.execute("""
    frame, spatial, scans = 1, 0, 0
    function FrameNumber() return frame end
    hook = {Add=function(k, id, fn) hook[k] = fn end}
    function scan() scans=scans+1 return {42,43} end
    function query(v,r) spatial=spatial+1 return {v.x,spatial} end
    ents={GetAll=scan,FindByClass=scan,FindByName=scan,FindByModel=scan,FindInSphere=query,FindInBox=query}
    player={GetAll=scan}
    """)
    if preallocate:
        lua.execute("table.new = require('table.new')")
    assert lua.execute(script("kEntCacheScript")) == "1"
    assert lua.execute(script("kEntCacheScript")) == "1"
    lua.execute("""
    for _,fn in ipairs({ents.GetAll,player.GetAll,ents.FindByClass}) do
        local t=fn('abc')
        t[1]=0
        assert(fn('abc')[1]==42)
    end
    assert(scans==3)
    hook.EntityRemoved(42)
    assert(ents.GetAll()[1]==42 and scans==4)
    for _,fn in ipairs({ents.FindByName,ents.FindByModel}) do
        local n=scans
        fn("dynamic") fn("dynamic")
        assert(scans==n+2)
    end
    for _,fn in ipairs({ents.FindByClass}) do
        local n=scans
        frame=20 fn("first")
        frame=39 fn("second")[1]=0
        frame=40 fn("first")
        assert(fn("second")[1]==42 and scans==n+4)
        frame=1 fn("second")
        hook.EntityRemoved(42) fn("second")
        fn(1) fn(1)
        assert(scans==n+8)
        for i=1,257 do fn(tostring(i)) end
        fn("257") fn("1")
        assert(scans==n+266)
    end
    for _,fn in ipairs({ents.FindInSphere,ents.FindInBox}) do
        local v={x=.001,y=2,z=3}
        local r=fn==ents.FindInSphere and 4 or {x=4,y=5,z=6}
        local n=spatial
        fn(v,r)[1]=99
        assert(fn(v,r)[1]==.001 and spatial==n+1)
        v.x=.002
        assert(fn(v,r)[1]==.002 and spatial==n+2)
        frame=frame+1
        assert(fn(v,r)[2]==n+3)
        hook.OnEntityCreated(1)
        assert(fn(v,r)[2]==n+4)
    end
    """)
print("LuaJIT hooks, timing, snapshots, exact coordinates, invalidation and allocation fallback passed")

ui=LuaRuntime()
ui.execute("""
t, frame, applied = 0, 1, 0
function FrameNumber() return frame end
function SysTime() return t end
function IsValid(x) return x and not x.removed end
hook={Add=function(k,id,f) hook[k]=f end}
si={SetModel=function() error("unpatched") end}
vgui={GetControlTable=function(k) if k=='SpawnIcon' then return si end end}
function panel()
  local icon={SetModel=function(self,mdl,skin,body)
    self.model,self.skin,self.body=mdl,skin,body
    t=t+.00025
    applied=applied+1
  end}
  return setmetatable({Icon=icon},{__index=si})
end
""")
assert ui.execute(script("kSpawnIconScript"))=="1"
ui.execute("""
local panels={}
for i=1,35 do panels[i]=panel() panels[i]:SetModel('m'..i) end
assert(applied==2)
hook.Think()
assert(applied==2)
panels[3].removed=true
panels[4]:SetModel('new',2,'123456789')
for i=1,30 do
  frame=frame+1
  local prev=applied
  hook.Think()
  assert(applied-prev<=2)
end
assert(applied==34 and panels[4].Icon.model=='new' and panels[4].Icon.skin==2)
assert(panels[4].Icon.body=='123456789' and panels[35].Icon.model=='m35')
""")
print("SpawnIcon budget, FIFO, removal and replacement passed")

materials=LuaRuntime()
materials.execute("""
hook={Add=function(event,id,fn) hook[event]=fn end}
surface={CreateFont=function() end}
local t=0
SysTime=function() return t end
Material=function(path,params)
    t=t+.003
    return {IsError=function() return path=='bad' end},3
end
""")
assert materials.execute(script("kFontDedupScript"))=="1"
materials.execute("""
local first=Material('first')
local second=Material('second')
for i=3,2049 do Material('m'..i) end
assert(Material('second')==second)
assert(Material('first')~=first)
assert(Material('first','smooth')~=Material('first'))
for _,p in ipairs({'bad','data/avatar.png','../data/chat.png','!dynamic'}) do
    assert(Material(p)~=Material(p))
end
local old=Material('existing')
assert(Material('existing')==old)
hook.Shkola_StreamReady('42')
assert(Material('existing')~=old)
assert(surface.__gt_mat_stats():find('peakMs=3.000',1,true))
assert(surface.__gt_mat_stats():find('loads=0',1,true))
""")
print("Material eviction, distinct flags, mutable paths and failures passed")

crc=LuaRuntime()
chunk=script("kAssetChecksum")
assert crc.execute(chunk)=="wait"
crc.execute("""
function native(s)
    if s:sub(1,4)=='GMAD' then return 'probe' end
    if s:sub(1,1)=='!' then return nil end
    return 'parallel'
end
util={CRC=function(...) return 'unknown' end}
""")
assert crc.execute(chunk,crc.globals().native)=="stock"
crc.execute("""
function util.CRC(s,...)
    if s=='a' then return '3904355907' end
    if type(s)=='string' and s:sub(1,4)=='GMAD' then return 'probe' end
    return 'original',select('#',...)
end
""")
assert crc.execute(chunk,crc.globals().native)=="active"
crc.execute("""
local big=string.rep('X',1048576)
assert(util.CRC(big)=='parallel')
assert(util.CRC('!'..big)=='original')
assert(util.CRC(big:sub(2))=='original')
assert(util.CRC({})=='original')
local v,n=util.CRC(big,nil)
assert(v=='original' and n==1)
""")
print("Large asset routing, unavailable native worker and incompatible checksum passed")

idle=LuaRuntime()
idle.execute("""
now,dt,loads=0,.03,0
SysTime=function() return now end
FrameNumber=function() return 1 end
RealFrameTime=function() return dt end
hook={Call=function() end,Add=function(k,id,f) hook[k]=f end,Remove=function(k) hook[k]=nil end}
util={PrecacheModel=function() loads=loads+1 now=now+.01 end}
file={Exists=function(m,id) assert(id=='GAME') return true end}
RPExtraTeams={{model={'a','b','a'}}}
""")
assert idle.execute(script("kSpawnExtrasScript"))=="1"
idle.execute("""
for i=1,100 do hook.Think() end
now=10
for i=1,100 do hook.Think() end
assert(loads==0)
dt=.005
for i=1,100 do hook.Think() end
assert(loads==1)
now=11
hook.Think()
assert(loads==2 and not hook.Think)
__gt_warm_set(false)
assert(not hook.Think)
RPExtraTeams={{model={'later'}}}
__gt_warm_set(true)
assert(hook.Think and __gt_mdlpw_total==1)
__gt_warm_set(false)
assert(not hook.Think and __gt_mdlpw_total==0)
__gt_warm_set(true)
now=22
for i=1,12 do if hook.Think then hook.Think() end end
assert(loads==3 and not hook.Think)
""")
print("Model loading waits for spare frames, backs off and drains passed")

stream=LuaRuntime()
stream.execute("""
now=0
SysTime=function() return now end
FrameNumber=function() return 1 end
RealFrameTime=function() return .003 end
hook={Call=function() end,Add=function(k,id,f) hook[k]=f end,Remove=function(k) hook[k]=nil end}
local pack={phase='verify'}
ShkolaStream={byModel={['pending.mdl']=pack,['mounted.mdl']=pack}}
RPExtraTeams={{model={'PENDING.mdl','missing.mdl','ready.mdl','mounted.mdl'}}}
loaded={}
checked={}
file={Exists=function(m,id)
    assert(id=='GAME')
    checked[m]=true
    return m~='missing.mdl'
end}
util={PrecacheModel=function(m) table.insert(loaded,m) end}
""")
assert stream.execute(script("kSpawnExtrasScript"))=="1"
stream.execute("""
now=10
for i=1,12 do hook.Think() end
assert(not checked['PENDING.mdl'] and checked['missing.mdl'])
assert(#loaded==1 and loaded[1]=='ready.mdl')
ShkolaStream.byModel['mounted.mdl'].phase='ready'
now=11
for i=1,12 do hook.Think() end
assert(#loaded==2 and loaded[2]=='mounted.mdl' and not hook.Think)
""")
print("Late material refresh, pending packs and missing model skips passed")

profiler=LuaRuntime()
profiler.execute("""
local original=function(...) return ... end
t={Think={example=original}}
hook={GetTable=function() return t end, Add=function(e,id,cb) t[e][id]=cb end}
timer={Simple=function(s,fn) done=fn end}
SysTime=os.clock
MsgN=function() end
isfunction=function(v) return type(v)=='function' end
istable=function(v) return type(v)=='table' end
before=original
""")
profiler.execute(script("kHookProfScript"))
profiler.execute("""
assert(before~=t.Think.example)
assert(select('#',t.Think.example())==0)
assert(select('#',t.Think.example(nil,1,2,nil,4,nil,5,nil))==8)
assert(select(7,t.Think.example(1,2,3,4,5,6,7))==7)
done()
assert(before==t.Think.example)
""")
print("Profiler preserves nils and result count, restores original callback")
