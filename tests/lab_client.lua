-- Local Sandbox only. One sample per unique rendered frame, no file I/O in the sample window.
local map=game.GetMap()
local responsive=false
local function currentMode() return engine.ActiveGamemode() end
local function mark(event) file.Append("turbo7marks.txt",event .. "\t" .. SysTime() .. "\n") end
mark("client_lua")
hook.Add("CreateMove","T7Input",function(cmd)
    if responsive or not IsValid(LocalPlayer()) or cmd:CommandNumber()<=0 then return end
    responsive=true
    mark("input_command")
    hook.Remove("CreateMove","T7Input")
end)
hook.Add("InitPostEntity","T7Ready",function()
    mark("entities")
    local last,first,prev,done=nil,nil,-1,false
    local samples,early,earlyLast={},{},nil
    hook.Add("PostRender","T7Samples",function()
        if done or prev==FrameNumber() or not IsValid(LocalPlayer()) then return end
        prev=FrameNumber()
        local now=SysTime()
        if not first then
            first=now
            earlyLast=now
            mark("first_render")
            print("T7VIEW",ScrW(),ScrH())
            return
        end
        if now-first<__WARM__ then
            early[#early+1]=(now-earlyLast)*1000
            earlyLast=now
            return
        end
        if earlyLast then
            early[#early+1]=(now-earlyLast)*1000
            earlyLast=nil
        end
        if last then samples[#samples+1]=(now-last)*1000 end
        last=now
        if now-first<__WARM__+__DURATION__ then return end
        done=true
        hook.Remove("PostRender","T7Samples")
        local cv={}
        for _,k in ipairs({"fps_max","r_3dsky","r_shadowrendertotexture","r_shadowmaxrendered","r_drawmodeldecals","r_eyes","r_teeth","r_flex","r_dynamic","r_maxdlights","r_lod","r_drawdetailprops","r_WaterDrawReflection","r_WaterDrawRefraction","mat_queue_mode","mat_vsync","mat_picmip","mat_antialias","mat_software_aa_strength_vgui","cl_downloadfilter","gmod_mcore_test"}) do
            if GetConVar(k) then cv[k]=GetConVar(k):GetString() end
        end
        if __CAPTURE__ then
            local jpeg=render.Capture({format="jpeg",quality=92,x=0,y=0,w=ScrW(),h=ScrH()})
            if jpeg then file.Write("turbo7scene.jpg",jpeg) end
        end
        file.Write("turbo7result_"..map..".txt",util.TableToJSON({ms=samples,warm_ms=early,mode=currentMode(),w=ScrW(),h=ScrH(),cv=cv,map=map,entities=#ents.GetAll(),pos=tostring(LocalPlayer():EyePos()),angles=tostring(LocalPlayer():EyeAngles()),lua_kib=collectgarbage("count")}))
        mark("complete")
        file.Write("turbo7done.txt","done")
    end)
end)
