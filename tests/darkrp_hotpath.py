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
    ents={GetAll=scan,FindByClass=scan,FindInSphere=query,FindInBox=query}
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
