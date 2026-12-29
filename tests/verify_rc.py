"""Offline Windows tests for one unpacked release candidate. Run from the root."""
import argparse, json, os, shutil, subprocess as sp, sys, time
from pathlib import Path

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("package",type=Path)
    parser.add_argument("--game",type=Path,help="optional marked copy for local engine ABI")
    a=parser.parse_args()
    if a.game:
        if (a.game/'.turbo-lab').read_text().strip()!='standalone-test-copy': raise ValueError('Not a lab copy')
    pkg=a.package.resolve()/'bin/win64'
    out=Path('dist')/('checks-'+str(time.time_ns()))
    out.mkdir(parents=True)
    print(out,flush=True)
    out=out.resolve()
    flags=['-target','x86_64-windows-gnu','-O3','-UNDEBUG']
    libs=['-luser32','-lgdi32','-lcomctl32','-lshlwapi','-ldwmapi','-lwinmm','-lws2_32','-liphlpapi','-ladvapi32']
    results={}
    def run(case,cmd,cwd=None):
        log=out/(case+'.txt')
        with log.open('w',encoding='utf8') as f:
            status=sp.call(cmd,stdout=f,stderr=sp.STDOUT,cwd=cwd)
        results[case]=status
        print(case,'passed' if status==0 else f'failed {status}',flush=True)
        if status: print(log.read_text(encoding='utf8',errors='replace')[-850:],flush=True)
        (out/'status.json').write_text(json.dumps(results,indent=1))
        return status==0
    lz=out/'lzma.o'
    if not run('lzma',['zig','cc',*flags,'-c','third_party/lzma/LzmaDec.c','-o',lz]): sys.exit(1)
    cases='config hotkeys visual_policy frame_window memory d3d_slots d3d_device gc_pacing material_commands asset_crc spawn_clock surface_upload worker_queues cpu_topology cpu_watcher game_route console'.split()
    for name in cases:
        exe=out/(name+'.exe')
        extra=['-DTURBO_RUNTIME'] if name=='config' else []
        if not run('build-'+name,['zig','c++',*flags,'-std=c++20',*extra,'tests/'+name+'.cpp',lz,*libs,'-o',exe]):continue
        if name=='d3d_device':
            broken=out/'unavailable.dll'
            if not run('build-unavailable',['zig','c++',*flags,'-std=c++20','-shared','tests/unavailable_backend.cpp','-o',broken]):continue
            for backend in (0,1):
                for state,res in [(0,1),(1,0),(1,1)]:
                    label=f'device-{backend}-{state}-{res}'
                    d=out/label
                    shutil.copytree(pkg,d)
                    ini=d/'gmod_turbo.ini'
                    lines=ini.read_text(encoding='utf-8-sig').splitlines()
                    for key,v in dict(UseDXVK=backend,EnableStateCache=state,EnableResourceCache=res,EnableServerBrowserTurbo=0,PrewarmOnBoot=0,EnablePageCachePrewarm=0).items():
                        assert sum(l.startswith(key+'=') for l in lines)==1
                        lines=[f'{key}={v}' if l.startswith(key+'=') else l for l in lines]
                    ini.write_text('\n'.join(lines)+'\n',encoding='utf8')
                    if run(label,[exe,d/'d3d9.dll'],out):
                        log=(d/'gmod_turbo.log').read_text(encoding='utf8',errors='replace')
                        if ('Backend=DXVK-Vulkan' if backend else 'Backend=Native-DX9') not in log:
                            results[label]=-1
            for suffix in ('classic','ex'):
                d=out/('fallback-'+suffix)
                shutil.copytree(out/'device-1-1-1',d,ignore=shutil.ignore_patterns('*.log','*cache*','d3d9_dxvk.dll'))
                shutil.copyfile(broken,d/'d3d9_dxvk.dll')
                cmd=[exe,d/'d3d9.dll']
                if suffix=='ex':cmd.append(suffix)
                if run(d.name,cmd,out):
                    log=(d/'gmod_turbo.log').read_text(encoding='utf8',errors='replace')
                    if not ('DXVK factory unavailable' in log and 'Backend=Native-DX9' in log):
                        results[d.name]=-1
            continue
        args=[out/'config-env'] if name=='config' else []
        run(name,[exe,*args],out)
        if name=='memory':run('orphan',[exe,'orphan'],out)
        if name=='console' and a.game:run('engine-abi',[exe,a.game.resolve()/'bin/win64'],out)
    for name in ['join_panel','viewmodel','darkrp_hotpath']:
        run(name,[sys.executable,'-X','utf8','tests/'+name+'.py'])
    run('loading',[sys.executable,'-X','utf8','tests/loading_lab.py','--tests-only'])
    run('ui',['pwsh','-NoProfile','-File','tests/ui.ps1'])
    print(out)
    sys.exit(int(any(results.values())))
if __name__=='__main__':main()
