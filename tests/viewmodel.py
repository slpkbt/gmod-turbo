"""Client-only compatibility regression. Requires lupa with LuaJIT."""
from darkrp_hotpath import script, LuaRuntime


def fixture():
    lua = LuaRuntime()
    lua.execute("""
    frame=1
    function FrameNumber() return frame end
    hook={Add=function(name,id,f) hook[name]=f end}
    ents={GetAll=function() return {} end}
    player={GetAll=ents.GetAll}
    em={}
    function FindMetaTable(name) return em end
    NULL=setmetatable({},{__index=em})
    valid=setmetatable({},{__index=em})
    function em:GetClass() assert(self~=NULL,'invalid class') return 'weapon_vape' end
    function em:SequenceDuration() assert(self~=NULL,'invalid duration') return 2 end
    function em:SetMaterial(m,...) assert(self~=NULL,'invalid material') self.mat=m return ... end
    """)
    assert lua.execute(script("kEntCacheScript")) == "1"
    return lua


if __name__ == "__main__":
    lua=fixture()
    lua.execute("""
    local stock=em.SetMaterial
    hook.InitPostEntity()
    assert(stock==em.SetMaterial)
    em.VapeOrigSetMaterial=stock
    function em:SetMaterial(m,...)
        if self:GetClass()=='weapon_vape' and m=='glow' then return end
        return self:VapeOrigSetMaterial(m,...)
    end
    local holster=assert(loadstring("local vm=... vm:SetMaterial('') return 0+vm:SequenceDuration()",
        '@addons/ws_949733637/lua/weapons/tf_weapon_medigun.lua'))
    assert(not pcall(holster,NULL))
    hook.InitPostEntity()
    local guarded=em.SetMaterial
    hook.OnReloaded()
    assert(guarded==em.SetMaterial)
    assert(holster(NULL)==0)
    assert(holster(valid)==2 and valid.mat=='')
    valid:SetMaterial('glow')
    assert(valid.mat=='')
    assert(valid:SetMaterial('metal',42)==42 and valid.mat=='metal')
    assert(not pcall(function() NULL:SetMaterial('') end))
    assert(not pcall(function() NULL:GetClass() end))
    assert(not pcall(function() NULL:SequenceDuration() end))
    """)
    print("Viewmodel guard, valid entities, unrelated errors and reload passed")
