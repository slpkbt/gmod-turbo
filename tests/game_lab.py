"""Run the same scene in a disposable, marked copy of the public Windows client."""
import argparse, ctypes as ct, hashlib, json, os, re, shutil, subprocess, time
from ctypes import wintypes as wt
from pathlib import Path
import psutil
from session_status import lock_state

HERE=Path(__file__).resolve().parent
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def window(pid):
    found=[]
    @ct.WINFUNCTYPE(wt.BOOL,wt.HWND,wt.LPARAM)
    def enum(hwnd,_):
        owner=wt.DWORD()
        ct.windll.user32.GetWindowThreadProcessId(wt.HWND(hwnd),ct.byref(owner))
        if owner.value==pid:
            rect=wt.RECT()
            ct.windll.user32.GetClientRect(wt.HWND(hwnd),ct.byref(rect))
            if rect.right>=600 and rect.bottom>=400:
                found.append(hwnd)
        return True
    ct.windll.user32.EnumWindows(enum,0)
    return found[0] if found else None

def run(args):
    root=args.game.resolve()
    if (root/'.turbo-lab').read_text().strip()!='standalone-test-copy' or 'steamapps' in str(root).lower():
        raise ValueError('Requires a standalone lab copy')
    if any((p.info['name'] or '').lower() in ['gmod_win64.exe','gmod.exe'] for p in psutil.process_iter(['name'])):
        raise RuntimeError('Game already running')
    gm=root/'garrysmod'
    dll=root/'bin/win64'
    data=gm/'data'
    data.mkdir(exist_ok=True)
    out=args.out.resolve()
    out.mkdir(parents=True,exist_ok=False)
    private=root/'bench_archive'/(out.name if out.parent.name=='raw' else out.parent.name+'.'+out.name)
    private.mkdir(parents=True,exist_ok=False)
    targets=[dll/n for n in ['d3d9.dll','gmod_turbo.ini','dxvk.conf','d3d9_dxvk.dll','gmod_turbo.log','gmodturbo_probe.exe']]
    if args.reuse:
        if args.installed or args.variant=='stock': raise ValueError('Cannot reuse this installation')
        for f in ('d3d9.dll','d3d9_dxvk.dll','dxvk.conf'):
            if sha(dll/f)!=sha(args.package/'bin/win64'/f): raise ValueError('Wrong installed binary')
        targets=[dll/'gmod_turbo.ini',dll/'gmod_turbo.log']
    if args.installed: targets=[dll/'gmod_turbo.log']
    targets.extend([gm/'console.log',gm/'cfg/config.cfg',gm/'cfg/autoexec.cfg',data/'turbo7done.txt',data/'turbo7marks.txt',data/'turbo7result_gm_construct.txt',data/'turbo7result_gm_flatgrass.txt'])
    targets.extend([data/'turbo7scene.jpg',data/'turbo7abort.txt',data/'turbo7first.txt',data/'turbo7again.txt'])
    if not args.installed: targets.append(dll/'gmod_turbo.profile.ini')
    screenshots=['lab-overview-ru.png','lab-overview-en.png','lab-loading-ru.png','lab-offer.png','lab-update.png','lab-ready.png']
    targets.extend([dll/f for f in screenshots])
    # Both versions ship the very same DXVK image. Keep its file identity
    # between runs. Rewriting the 64-bit backend payload on every
    # launch measured cold file-open latency, not a normal repeat start.
    parked=root/'bench_archive/dxvk-inactive.dll'
    if args.warm_backend and not args.installed:
        active=dll/'d3d9_dxvk.dll'
        if active.exists():
            if parked.exists(): raise ValueError('Ambiguous lab DXVK state')
            active.rename(parked)
    for f in targets:
        if f.exists(): f.rename(private/f.name)
    # A missing config lets the game import a stale Steam Cloud config on startup.
    clean=root/'bench_archive/config-clean.cfg'
    if not clean.exists(): shutil.copyfile(gm/'cfg/config_default.cfg',clean)
    if re.search(rb'(?i)\balias\s+"?a"?\s+"?a\b',clean.read_bytes()):
        raise ValueError('Recursive alias in benchmark seed')
    shutil.copyfile(clean,gm/'cfg/config.cfg')
    (gm/'cfg/autoexec.cfg').write_text('// Isolated benchmark\necho T7_CONFIG_READY\n')
    meta=dict(gamemode=args.mode,scene=args.scene,source='loopback' if args.server else 'listen',test=out.name,variant=args.variant,duration=args.duration,warm=args.warm)
    expected=(args.duration+args.warm)*(2 if args.changelevel or args.reconnect else 1)
    meta.update(cache='warm',order=args.order,capture=args.capture,reconnect=args.reconnect,changelevel=args.changelevel,
                fixtures={p.name:sha(p) for p in (clean,HERE/'lab_server.lua',HERE/'lab_client.lua',HERE/'lab_menu.lua')})
    if args.addon:
        if args.server or args.scene!='lua': raise ValueError('Add-on fixture requires a local Lua scene')
        addon=gm/'addons/turbo_lab/lua/autorun/client/turbo_load.lua'
        addon.parent.mkdir(parents=True,exist_ok=True)
        if any(x.name!='turbo_lab' for x in (gm/'addons').iterdir()): raise ValueError('Unexpected addons')
        if addon.exists() and sha(addon)!=sha(HERE/'lab_addon.lua'): raise ValueError('Unexpected add-on file')
        if not addon.exists(): shutil.copyfile(HERE/'lab_addon.lua',addon)
        meta['fixtures']['addon']=sha(addon)
    if args.installed:
        if args.variant!='v700' or args.setting: raise ValueError('Expected managed package without overrides')
        for f in ('d3d9.dll','d3d9_dxvk.dll','gmodturbo_probe.exe','GModTurbo.Update.exe'):
            if sha(dll/f)!=sha(args.package/'bin/win64'/f): raise ValueError('Wrong installed binary')
        meta.update(installed=True,dll=sha(dll/'d3d9.dll'),ini=sha(dll/'gmod_turbo.ini'),overrides=[])
    elif args.variant!='stock':
        src=args.package/'bin/win64'
        for f in ('d3d9.dll','dxvk.conf','d3d9_dxvk.dll'):
            if args.warm_backend and f=='d3d9_dxvk.dll' and parked.exists():
                if sha(parked)!=sha(src/f): raise ValueError('Inconsistent DXVK package')
                parked.rename(dll/f)
            elif not args.reuse: shutil.copyfile(src/f,dll/f)
        meta["reused"]=args.reuse
        ini=(src/'gmod_turbo.ini').read_text(encoding='utf-8-sig')
        for k,v in {'BorderlessFullscreen':0,'PrewarmOnBoot':0,'EnableServerBrowserTurbo':0,'SkipStartupWorkshop':0,'EnableFastQuit':0,'FpsMax':0,'EnableHotkeys':0}.items():
            ini=re.sub('(?mi)^'+k+'=.*$',k+'='+str(v),ini)
        for k,v in args.setting:
            ini,n=re.subn('(?mi)^'+re.escape(k)+'=.*$',k+'='+v,ini)
            if n!=1: raise ValueError('Expected a single setting '+k)
        meta['overrides']=args.setting
        (dll/'gmod_turbo.ini').write_text(ini,encoding='utf8')
        meta['dll']=sha(dll/'d3d9.dll')
        meta['ini']=sha(dll/'gmod_turbo.ini')
    meta['warm_backend']=args.warm_backend
    if args.server:
        if args.mode!='sandbox': raise ValueError('Server harness runs Sandbox only')
        server=args.server.resolve()
        import ipaddress
        host=(server/'lab.ip').read_text().strip()
        if not ipaddress.ip_address(host).is_private or not any(
                a.address==host for items in psutil.net_if_addrs().values() for a in items):
            raise ValueError('Host must be an address of this PC')
        if (server/'.turbo-lab').read_text().strip()!='standalone-test-server': raise ValueError('lab server only')
    menu=gm/'lua/menu/menu.lua'
    original=menu.with_suffix('.lab-original')
    if not original.exists(): shutil.copyfile(menu,original)
    script=(HERE/'lab_menu.lua').read_text().replace('__TIMEOUT__',str(expected+65)).replace('__REQUEST__','RunConsoleCommand("map","'+args.map+'")')
    if args.server:
        script=script.replace('RunConsoleCommand("map","'+args.map+'")','JoinServer("127.0.0.1:27170")')
    script=script.replace('__REPEAT__',str(args.reconnect).lower()).replace('__RELOAD__',str(args.changelevel).lower())
    if args.server:
        script=script.replace('127.0.0.1:27170',host+':27170')
        if args.trace_server:
            if host!='127.0.0.1': raise ValueError('Diagnostics require loopback')
            script=script.replace('JoinServer("127.0.0.1:27170")','RunConsoleCommand("connect","127.0.0.1:27170")')
            script=script.replace('timer.Simple(0.35,', 'timer.Simple(1.0,')
            script=script.replace(str(expected+65)+' then',str(expected+24)+' then')
        meta['source']='loopback' if host=='127.0.0.1' else 'host-local'
    menu.write_bytes(original.read_bytes()+b'\n'+script.encode())
    client=(HERE/'lab_client.lua').read_text().replace('__DURATION__',str(args.duration)).replace('__WARM__',str(args.warm)).replace('__CAPTURE__',str(args.capture).lower())
    (gm/'lua/autorun/client/t7_lab.lua').write_text(client)
    sv=(HERE/'lab_server.lua').read_text().replace('__SCENE__',args.scene)
    (gm/'lua/autorun/server/t7_lab.lua').write_text(sv)
    if args.server:
        for side,content in [('client',client),('server',sv)]:
            if (server/'garrysmod/lua/autorun'/side/'t7_lab.lua').read_text(encoding='utf-8-sig').strip()!=content.strip():
                raise ValueError('Start lab server with matching templates and timings first')
    cmd=['gmod_win64.exe','-steam','-novid','-windowed','-w','1920','-h','1080','-nosound','-noaddons','-noworkshop','-condebug','-nocrashdialog','+fps_max','0','+mat_vsync','0','+fps_max_nofocus','0','+gamemode',args.mode,'+sv_lan','1','+maxplayers','1']
    if args.addon:cmd.remove('-noaddons')
    if args.server:
        if not args.auto_bind: cmd.extend(['-ip',host])
        if args.trace_server:
            cmd.extend(['+developer','1','+version','+find','net_showudp','+net_showudp','1','+net_showudp_oob','1'])
    if args.qhd:
        cmd[cmd.index('1920')]='2560'
        cmd[cmd.index('1080')]='1440'
        cmd.append('-noborder')
    meta['video']='2560x1440' if args.qhd else '1920x1080'
    meta['command']=cmd
    si=subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow=0
    # The client copies Steam Cloud settings over even an existing file. Deny
    # writes for the lifetime of this test only, without editing the cloud copy.
    kernel=ct.WinDLL('kernel32',use_last_error=True)
    kernel.CreateFileW.restype=wt.HANDLE
    guard=kernel.CreateFileW(str(gm/'cfg/config.cfg'),0x80000000,1,None,3,0,None)
    if guard==wt.HANDLE(-1).value: raise ct.WinError(ct.get_last_error())
    meta["session"]=[[0,lock_state()]]
    start=time.perf_counter()
    try:
        p=subprocess.Popen([str(root/cmd[0]),*cmd[1:]],cwd=root,startupinfo=si)
    except BaseException:
        kernel.CloseHandle(wt.HANDLE(guard))
        raise
    proc=psutil.Process(p.pid)
    threads=[]
    primary=None
    marks=data/'turbo7marks.txt'
    seen=0
    events=[]
    monitor=[]
    hwnd=None
    started_scene=interaction_thread=None
    if args.interaction:
        import threading
        from interaction_lab import exercise
        def interact():
            meta['interaction']=exercise(root,p.pid,hwnd)
    while p.poll() is None:
        t=time.perf_counter()-start
        if not hwnd:
            hwnd=window(p.pid)
            if hwnd: meta['window']=t
        if marks.exists():
            lines=marks.read_text(errors='replace').splitlines()
            for line in lines[seen:]:
                label,_,qpc=line.partition('\t')
                if qpc:
                    events.append([label,t,qpc])
                    seen+=1
                    if label=='first_render': started_scene=t
                    print(label,round(t,3),flush=True)
        if args.interaction and hwnd and started_scene and t-started_scene>=3 and interaction_thread is None:
            interaction_thread=threading.Thread(target=interact,daemon=True)
            interaction_thread.start()
        if not monitor or t-monitor[-1][0]>.25:
            if len(monitor)%4==0:
                status=lock_state()
                if status!=meta['session'][-1][1]: meta['session'].append([round(t,3),status])
            try:
                cpu=proc.cpu_times()
                mem=proc.memory_info()
                io=proc.io_counters()
                tids=proc.threads()
                if tids:
                    if primary is None: primary=tids[0].id
                    leader=next((th for th in tids if th.id==primary),tids[0])
                    threads.append([t,leader.id,leader.user_time+leader.system_time,
                                    sum(th.user_time+th.system_time for th in tids)])
                monitor.append([t,cpu.user,cpu.system,mem.rss,mem.peak_wset,mem.private,io.read_bytes,io.write_bytes,proc.num_threads()])
            except psutil.Error: pass
        if t>expected+90:
            if hwnd: ct.windll.user32.PostMessageW(wt.HWND(hwnd),0x10,0,0)
            meta['timeout']=True
            break
        time.sleep(.012 if len(events)<5 else .045)
    kernel.CloseHandle(wt.HANDLE(guard))
    if interaction_thread: interaction_thread.join(timeout=3)
    if args.interaction: print('Interaction',meta.get('interaction','unverified'))
    meta['thread_samples']=threads
    logs=dll/'gmod_turbo.log'
    if logs.exists():
        lines=logs.read_text(encoding='utf8',errors='replace').splitlines()
        chosen=[line for line in lines if any(key in line for key in ('Config 7 |','native scene,','STATS |','FastBoot | requested','FastJoin | script calls','[Spawn]', '[SpikeCatcher]', '[JoinGap]','[CONSOLE] [GMod Turbo','shutdown complete','VFileSystem022','SurfaceTurbo |','FRAME |','TAILS |','[LabOverlay]','[LabScene]','[UpdateLab]','[Updates]','GMod Turbo x64 '))]
        (out/'turbo.txt').write_text('\n'.join(chosen)+'\n',encoding='utf8')
    meta.update(exit=p.poll(),wall=time.perf_counter()-start,events=events,process=monitor)
    (out/'run.json').write_text(json.dumps(meta,indent=1))
    for f in screenshots:
        if (dll/f).exists(): shutil.copyfile(dll/f,out/f)
    if (data/'turbo7first.txt').exists(): shutil.copyfile(data/'turbo7first.txt',out/'first.json')
    result=data/('turbo7result_'+args.map+'.txt')
    if args.changelevel: result=data/'turbo7result_gm_flatgrass.txt'
    if (data/'turbo7scene.jpg').exists(): shutil.copyfile(data/'turbo7scene.jpg',out/'scene.jpg')
    if result.exists():
        shutil.copyfile(result,out/'frames.json')
        info=json.loads(result.read_text())
        print(info['mode'],len(info['ms']),info['pos'],info['angles'],info['w'],info['h'],info['cv'])
    print('exit',meta['exit'],'wall',round(meta['wall'],3))
    if args.addon:
        if not any(k=='addon_ready' for k,_,_ in events): raise RuntimeError('Addon not active')
        addon.rename(private/'turbo_load.lua')
    if result.exists() and info.get('mode')!=args.mode: raise RuntimeError('Wrong gamemode')
    if args.reconnect or args.changelevel:
        if sum(1 for label,_,_ in events if label=='complete') != 2:
            raise RuntimeError('Second session missing')
    if meta['exit']!=0 or not result.exists(): raise RuntimeError('Incomplete run')
if __name__=='__main__':
    a=argparse.ArgumentParser()
    a.add_argument('game',type=Path)
    a.add_argument('out',type=Path)
    a.add_argument('variant',choices=['stock','v630','v700'])
    a.add_argument('--package',type=Path,default=HERE.parent/'dist/GModTurbo-x64')
    a.add_argument('--map',choices=['gm_construct','gm_flatgrass'],default='gm_construct')
    a.add_argument('--setting',nargs=2,action='append',default=[])
    a.add_argument('--server',type=Path)
    a.add_argument('--auto-bind',action='store_true')
    a.add_argument('--trace-server',action='store_true')
    a.add_argument('--warm-backend',action='store_true')
    a.add_argument('--reuse',action='store_true')
    a.add_argument('--installed',action='store_true')
    a.add_argument('--qhd',action='store_true')
    a.add_argument('--addon',action='store_true')
    a.add_argument('--interaction',action='store_true')
    a.add_argument('--order',type=int,default=0)
    a.add_argument('--mode',choices=['sandbox','darkrp'],default='sandbox')
    a.add_argument('--scene',choices=['empty','props','physics','npc','lua'],default='empty')
    a.add_argument('--reconnect',action='store_true')
    a.add_argument('--changelevel',action='store_true')
    a.add_argument('--capture',action='store_true')
    a.add_argument('--duration',type=int,default=12)
    a.add_argument('--warm',type=int,default=5)
    args=a.parse_args()
    if args.warm<0 or args.duration<1: a.error('Expected nonnegative warmup and positive duration')
    if (args.reconnect and args.changelevel) or (args.changelevel and args.server) or ((args.reconnect or args.changelevel) and args.map!='gm_construct'):
        a.error('reconnect or changelevel require gm_construct, changelevel needs listen server')
    if args.interaction and (args.addon or args.server or args.duration<23 or args.variant!='v700'):
        a.error('Interaction tests require a local Turbo 7 game with at least 23 seconds')
    run(args)
