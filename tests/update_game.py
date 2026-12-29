"""One signed upgrade at a time in a disposable, marked Garry's Mod installation.
Run on Windows with both builds from the same checkout. See release7/UPDATES.md.
"""
import argparse, contextlib, hashlib, http.server, json, os, shutil, subprocess, sys, threading, time
from pathlib import Path
from urllib.parse import urlsplit

PAYLOAD = ('d3d9.dll', 'GModTurbo.Update.exe', 'd3d9_dxvk.dll', 'gmodturbo_probe.exe',
           'gmod_turbo.ini', 'dxvk.conf')
ASSETS = ('GModTurbo-x64.zip', 'turbo-update.json', 'turbo-update.sig')
def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def feed(root, requests):
    manifest=json.loads((root/'turbo-update.json').read_text())
    assert manifest['version']=='7.0.0' and digest(root/ASSETS[0])==manifest['sha256']
    assets={name:(root/name).read_bytes() for name in ASSETS}
    assert len(assets['turbo-update.sig'])==384
    release=dict(draft=False,prerelease=False,tag_name='v7.0.0',published_at='2026-12-29T00:00:00Z',
        assets=[dict(name=name,size=len(data),state='uploaded') for name,data in assets.items()],
        body="GMod Turbo 7.0.0\n• New F11 settings and console\n• Improved frame pacing and loading\n• Signed updates with rollback\nLocal release test")
    class Feed(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            path=urlsplit(self.path).path
            requests.append(path)
            if path=='/releases':
                data=json.dumps([release]).encode()
            elif path.startswith('/download/v7.0.0/') and path.split('/')[-1] in assets:
                data=assets[path.split('/')[-1]]
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header('Content-Length',str(len(data)))
            self.send_header('Content-Type','application/octet-stream')
            self.end_headers()
            self.wfile.write(data)
        def log_message(self,*args): pass
    return Feed

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('game',type=Path)
    parser.add_argument('old',type=Path,help='lab build root with GModTurbo-x64 subdirectory')
    parser.add_argument('new',type=Path,help='release build root with a test-signed manifest')
    parser.add_argument('out',type=Path)
    parser.add_argument('--port',type=int,default=38271)
    parser.add_argument('--cycles',type=int,default=5)
    parser.add_argument('--cases',nargs='*',choices=['cancel','later','skip'],default=['cancel','later','skip'])
    a=parser.parse_args()
    game=a.game.resolve()
    if (game/'.turbo-lab').read_text().strip()!='standalone-test-copy' or 'steamapps' in str(game).lower():
        raise ValueError('Disposable game copy only')
    old=a.old.resolve()/'GModTurbo-x64'
    new=a.new.resolve()/'GModTurbo-x64'
    dll=Path('bin/win64')
    live=game/dll
    vault=live/'_gmod_turbo_v7'
    updates=vault/'updates'
    report=a.out.resolve()
    report.mkdir(parents=True,exist_ok=False)
    def state():
        return json.loads((vault/'state.json').read_text(encoding='utf-8-sig'))
    def setup(pkg,action):
        result=subprocess.run(['pwsh','-NoProfile','-File',pkg/(action+'.ps1'),'-GModPath',game],
                              text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        if result.returncode:
            print(result.stdout)
            raise RuntimeError('Installer failed')
    def launch(pkg,case,plan='',duration=8):
        folder=report/(report.name+'-'+case)
        args=[sys.executable,'-B',Path(__file__).with_name('game_lab.py'),game,folder,'v700',
              '--installed','--package',pkg,'--warm','3','--duration',str(duration)]
        env=dict(os.environ,TURBO_LAB_CHOICE=plan)
        start=time.monotonic()
        with (report/(case+'.txt')).open('w') as f:
            p=subprocess.Popen(args,env=env,stdout=f,stderr=subprocess.STDOUT)
            held=False
            scheduled=False
            while p.poll() is None:
                if (folder/'run.json').exists(): break
                if plan=='exit' and not held and (updates/'update.log').exists():
                    recent=(updates/'update.log').read_text(encoding='utf8').splitlines()[log_start:]
                    if any('status=Scheduled' in l for l in recent):
                        scheduled=True
                        import psutil
                        for proc in psutil.process_iter(['name','exe']):
                            if (proc.info['name'] or '').lower()!='gmod_win64.exe': continue
                            if str(proc.info['exe']).lower()!=str(game/'gmod_win64.exe').lower():continue
                            if any(Path(m.path)==live/'d3d9.dll' for m in proc.memory_maps()):
                                assert digest(live/'d3d9.dll')==before['d3d9.dll']
                                held=True
                time.sleep(.12)
            code=p.wait()
        if code: raise RuntimeError(case+' incomplete, see private lab log')
        run=json.loads((folder/'run.json').read_text())
        assert run['exit']==0 and run['dll']==digest(pkg/dll/'d3d9.dll')
        assert 'first_render' in [key for key,*_ in run['events']]
        log=(folder/'turbo.txt').read_text(encoding='utf8')
        assert ('GMod Turbo x64 '+('7.0.0-rc.1' if pkg==old else '7.0.0')+' |') in log,log[:270]
        assert '30 successful presents version=' in log
        if plan:
            assert 'toast=1 notified=1' in log and 'details=1 choice='+plan+' accepted=1' in log,log[-640:]
            if plan=='exit':
                assert 'ready=1 choice=exit accepted=1' in log and held and scheduled,(held,scheduled)
        return dict(exit=run['exit'],seconds=round(time.monotonic()-start,3),mapped_before_exit=held)
    requests=[]
    before={k:digest(old/dll/k) for k in PAYLOAD[:4]}
    after={k:digest(new/dll/k) for k in PAYLOAD[:4]}
    assert before['d3d9.dll']!=after['d3d9.dll'] and before['GModTurbo.Update.exe']!=after['GModTurbo.Update.exe']
    if any((live/name).exists() for name in PAYLOAD): raise RuntimeError('Expected clean lab installation')
    if (vault/'state.json').exists() and state().get('History'): raise ValueError('Existing installation')
    with http.server.ThreadingHTTPServer(('127.0.0.1',a.port),feed(a.new,requests)) as server, contextlib.ExitStack() as shutdown:
        worker=threading.Thread(target=server.serve_forever,daemon=True)
        worker.start()
        shutdown.callback(worker.join)
        shutdown.callback(server.shutdown)
        rows=[]
        for case in a.cases+['cycle'+str(i+1) for i in range(a.cycles)]:
            print(time.strftime('%H:%M:%S'),case,flush=True)
            requests.clear()
            setup(old,'install')
            updates.mkdir(exist_ok=True)
            # Archive prior lab preferences and API cache, never user installations.
            saved=game/'bench_archive'/(report.name+'-prefs-'+case)
            saved.mkdir()
            for name in ['preferences.ini','releases-v1.json','blocked.txt','releases-rate.utc']:
                if (updates/name).exists(): (updates/name).rename(saved/name)
            log=updates/'update.log'
            log_start=len(log.read_text(encoding='utf8').splitlines()) if log.exists() else 0
            ini=live/'gmod_turbo.ini'
            ini.write_bytes(ini.read_bytes().replace(b'[Interface]',b'[Interface]\r\nRussian=0').replace(b'Sounds=1',b'Sounds=0')+b'\r\n; Keep this user comment\r\n')
            profile=live/'gmod_turbo.profile.ini'
            if not profile.exists(): shutil.copyfile(ini,profile)
            user=live/'gmod_turbo.lab-profile.ini'
            if not user.exists(): user.write_bytes(b'[Profile]\r\nCustom=1\r\n')
            settings={p.name:digest(p) for p in [ini,live/'dxvk.conf',profile,user]}
            action='exit' if case.startswith('cycle') else case
            row=dict(case=case,old=before,target=after,settings=settings)
            row['first']=launch(old,case,action)
            for _ in range(150):
                if action!='exit' or state().get('AwaitingHealth'): break
                time.sleep(.15)
            installed={k:digest(live/k) for k in before}
            row['installed']=installed
            assert all(digest(live/name)==h for name,h in settings.items())
            if action=='exit':
                assert installed==after and state()['AwaitingHealth']['Version']=='7.0.0'
                row['second']=launch(new,case+'-new',duration=4)
                assert not state().get('Pending') and not state().get('AwaitingHealth')
                assert 'Confirmed startup of 7.0.0' in log.read_text(encoding='utf8').split('Download accepted')[-1]
            else:
                assert installed==before and not state().get('Pending') and not state().get('Prepared')
                if action!='cancel':
                    assert not any('/download/' in path for path in requests)
                    row['second']=launch(old,case+'-again',duration=4)
                    # A cache hit can still return the same package to the watcher.
                    # Check its final UI decision instead of counting feed matches.
                    again=(report/(report.name+'-'+case+'-again')/'turbo.txt').read_text(encoding='utf8')
                    expected='phase=8 ' if case=='skip' else 'phase=7 '
                    assert expected in again and 'phase=3 ' not in again and 'toast=1' not in again
                    row['repeat_ui']='skipped' if case=='skip' else 'deferred'
            lines=log.read_text(encoding='utf8').splitlines()[log_start:]
            assert any('status=Available' in l for l in lines)
            assert requests.count('/releases')==1,requests
            if action=='exit':
                second=(report/(report.name+'-'+case+'-new')/'turbo.txt').read_text(encoding='utf8')
                assert 'phase=3 ' not in second and 'phase=15 ' in second
                row['repeat_ui']='installed'
            assert all(digest(live/name)==h for name,h in settings.items())
            row['events']=[l.split(' ',1)[-1] for l in lines if any(t in l for t in ['status=','Confirmed startup','Game process','verified package','verified signed','Installation accepted','Worker '])]
            row['http']=list(requests)
            setup(new if action=='exit' else old,'uninstall')
            assert all(not (live/name).exists() for name in PAYLOAD)
            assert digest(user)==settings[user.name] and digest(profile)==settings[profile.name]
            rows.append(row)
            (report/'results.json').write_text(json.dumps(rows,indent=2),encoding='utf8')
            print('PASS',case,flush=True)

if __name__=='__main__':main()
