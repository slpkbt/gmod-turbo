"""Check the actual menu bootstrap against a persistent loading panel."""
from pathlib import Path
from lupa.luajit21 import LuaRuntime

text = (Path(__file__).resolve().parents[1] / "src/server_browser_turbo.cpp").read_text(encoding="utf8")
script = text.split('kMenuLuaBootstrap = R"LUA(', 1)[1].split('-- Chromium JS Batcher', 1)[0]
lua = LuaRuntime()
lua.execute("""
GetServers, pnlMainMenu, serverlist = {}, {}, {}
function IsValid(lp) return lp ~= nil end
raw, checked, shown, enabled = 'Workshop', 0, 0, true
file = { Exists = function() checked = checked + 1 return present end }
function GetLoadStatus() return raw end
function SysTime() return 2 end
panel = {
    OnActivate = function() return 12 end,
    CheckForStatusChanges = function(self) shown=shown+1 self:StatusChanged(GetLoadStatus()) end,
    StatusChanged = function(self, s) last=s end
}
function GetLoadPanel() return panel end
function JoinServer(s) return s end
function connected(addr)
    if addr then received=addr end
end
function fast() return enabled end
""")
lua.execute(script, None, None, None, None, None, lua.globals().connected, lua.globals().fast)
lua.execute("""
assert(JoinServer('example.test:1234')==received)
local p=GetLoadPanel()
assert(p:OnActivate()==12)
for i=1,1000 do p:CheckForStatusChanges() end
assert(shown==1 and last=='Workshop')
raw='Lua'
p:CheckForStatusChanges()
assert(shown==2 and last=='Lua')
present=false
assert(p:FileNeedsDownload('a')==1 and p:FileNeedsDownload('a')==1 and checked==1)
present=true
p:OnActivate()
p:CheckForStatusChanges()
assert(shown==3 and p:FileNeedsDownload('a')==0 and checked==2)
enabled=false
p:CheckForStatusChanges()
p:CheckForStatusChanges()
assert(shown==5)
""")
print("Menu address, status changes, session reset and disabled path passed")
