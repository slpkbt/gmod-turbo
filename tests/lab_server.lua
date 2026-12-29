local scene="__SCENE__"
local prepared=false
local function prepare(origin)
    if prepared or scene=="empty" then return end
    prepared=true
    local count=({npc=30,physics=112,props=384,lua=256})[scene]
    local made=0
    for i=0,count-1 do
        local kind=scene=="npc" and "npc_citizen" or scene=="lua" and "base_anim" or "prop_physics"
        local ent=ents.Create(kind)
        if IsValid(ent) then
            if scene~="npc" then ent:SetModel("models/props_junk/wood_crate001a.mdl") end
            local row=i%16
            ent:SetPos(origin + Vector((row-7.5)*52,230+math.floor(i/16)%8*65,30+math.floor(i/128)*52))
            ent:Spawn()
            if scene=="props" and IsValid(ent:GetPhysicsObject()) then ent:GetPhysicsObject():EnableMotion(false) end
            if scene=="physics" and IsValid(ent:GetPhysicsObject()) then
                local obj=ent:GetPhysicsObject()
                timer.Create("T7Physics"..i,.8,0,function()
                    if IsValid(obj) then obj:Wake() obj:SetVelocity(Vector(0,0,180)) end
                end)
            end
            made=made+1
        end
    end
    print("T7SCENE",scene,made)
end
hook.Add("PlayerSpawn","T7Place",function(ply)
    timer.Simple(0.2,function()
        if not IsValid(ply) then return end
        if game.GetMap()=="gm_construct" then
            ply:SetPos(Vector(-550,-1240,-143))
            ply:SetEyeAngles(Angle(0,85,0))
        else
            ply:SetPos(Vector(0,0,-12223))
            ply:SetEyeAngles(Angle(0,0,0))
        end
        ply:Freeze(true)
        prepare(ply:GetPos())
    end)
end)
