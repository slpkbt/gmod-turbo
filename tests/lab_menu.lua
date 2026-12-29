-- This file is loaded only by the disposable local benchmark copy.
local start, sent, ready, again = SysTime(), false, false, false
local function mark(event)
    file.Append("turbo7marks.txt", event .. "\t" .. SysTime() .. "\n")
    print("T7MARK " .. event)
end
mark("menu_lua")
timer.Create("T7Menu", 0.03, 0, function()
    if file.Exists("turbo7abort.txt","DATA") then timer.Remove("T7Menu") mark("abort") RunGameUICommand("quit") return end
    if (__REPEAT__ or __RELOAD__) and file.Exists("turbo7done.txt","DATA") and not again then
        again=true
        file.Write("turbo7first.txt",file.Read("turbo7result_gm_construct.txt","DATA") or "")
        file.Rename("turbo7done.txt","turbo7again.txt")
        if __REPEAT__ then
            mark("disconnect")
            RunConsoleCommand("disconnect")
            timer.Simple(2,function()
                mark("reconnect")
                __REQUEST__
            end)
        else
            mark("changelevel")
            RunConsoleCommand("changelevel","gm_flatgrass")
        end
        return
    end
    if file.Exists("turbo7done.txt","DATA") or SysTime() - start > __TIMEOUT__ then
        timer.Remove("T7Menu")
        mark("exit")
        RunGameUICommand("quit")
        return
    end
    if ready then return end
    if not sent and IsValid(pnlMainMenu) and IsValid(pnlMainMenu.HTML) then
        sent = true
        mark("panel")
        pnlMainMenu.HTML:AddFunction("t7lab","ready",function()
            if ready then return end
            ready=true
            mark("menu_dom")
            timer.Simple(0.35, function()
                mark("map_request")
                __REQUEST__
            end)
        end)
        pnlMainMenu.HTML:QueueJavascript([[
            (function probe(){
                var a=document.querySelector("a[href='#/newgame/']");
                if (a && a.offsetWidth && a.textContent.trim().length && window.t7lab) {
                    requestAnimationFrame(function(){t7lab.ready()});
                } else setTimeout(probe,20);
            })();
        ]])
    end
end)
