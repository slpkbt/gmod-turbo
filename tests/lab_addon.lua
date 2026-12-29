-- Synthetic client add-on for the isolated prop/GC stress scene only.
-- Query live entities and paint visible labels, like an ownership HUD.
local getCached = ents.GetAll
local function register()
    local labels = {}
    for i = 1, 256 do labels[i] = string.format("Object %03d", i) end
    local ticking = false
    hook.Add("HUDPaint", "TurboLabLabels", function()
        local list = getCached()
        local painted = 0
        surface.SetFont("DermaDefault")
        for _, ent in ipairs(list) do
            if IsValid(ent) and ent:GetClass() == "base_anim" then
                local p = ent:WorldSpaceCenter():ToScreen()
                if p.visible then
                    painted = painted + 1
                    local label = labels[ent:EntIndex() % 256 + 1]
                    local w,h = surface.GetTextSize(label)
                    surface.SetDrawColor(20,28,39,155)
                    surface.DrawRect(p.x - w * .5 - 4, p.y - h, w + 8, h + 2)
                    surface.SetTextColor(198,238,255)
                    surface.SetTextPos(p.x - w * .5, p.y - h)
                    surface.DrawText(label)
                end
            end
        end
        if not ticking and painted >= 128 then
            ticking = true
            file.Append("turbo7marks.txt","addon_ready\t"..SysTime().."\n")
        end
    end)
end
hook.Add("InitPostEntity","TurboLabAddon",register)
