local f=assert(io.open("src/engine_patch.cpp","rb"))
local code=assert(f:read("*a"):match('static std::string consoleArguments.-R"lua%((.-)%)lua"'))
f:close()
local complete=assert((loadstring or load)(code))
concommand={AutoComplete=function(cmd,rest,args)
    if cmd=="addon" then
        assert(args[1]=="те" and rest==" те")
        return {"addon тест","addon текст"}
    end
end}
file={Find=function(mask,where)
    assert(where=="GAME")
    if mask=="maps/*.bsp" then return {"gm_flatgrass.bsp","gm_construct.bsp"} end
    assert(mask=="cfg/*.cfg")
    return {"autoexec.cfg"}
end}
assert(complete("addon те")=="addon тест\naddon текст")
assert(complete("map gm_c")=="map gm_construct")
assert(complete("exec au")=="exec autoexec.cfg")
assert(complete("exec ../")==nil)
assert(complete("unknown arg")==nil)
print("PASS addon, map, exec and unknown arguments")
