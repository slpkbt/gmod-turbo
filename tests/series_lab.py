"""Run a balanced sequence of real clients, one at a time, in the marked copy."""
import argparse, hashlib, json, subprocess as sp, sys, time
from pathlib import Path
from summarize_lab import read

ORDERS=[('stock','v630','v700'),('v630','v700','stock'),('v700','stock','v630'),
        ('v700','v630','stock'),('v630','stock','v700'),('stock','v700','v630')]
SCENES=('empty','props','physics','npc','lua','darkrp','qhd')
def file_id(path): return hashlib.sha256(path.read_bytes()).hexdigest()

def main():
    p=argparse.ArgumentParser()
    p.add_argument('game',type=Path)
    p.add_argument('base630',type=Path)
    p.add_argument('candidate',type=Path)
    p.add_argument('--out',type=Path,default=Path('release7/raw'))
    p.add_argument('--scenes',nargs='+',choices=SCENES+('addon','rejoin','dedicated'),default=SCENES)
    p.add_argument('--rounds',type=int,default=6)
    p.add_argument('--warm',type=int,default=5)
    p.add_argument('--duration',type=int,default=12)
    p.add_argument('--label',default='final',choices=['final','pilot7','rc-trial'])
    p.add_argument('--server',type=Path)
    p.add_argument('--capture',action='store_true')
    args=p.parse_args()
    pkgs={'v630':args.base630,'v700':args.candidate}
    builds={k:file_id(pkg/'bin/win64/d3d9.dll') for k,pkg in pkgs.items()}
    if len(set(builds.values()))!=2:raise ValueError('Two distinct DLLs required')
    exe=Path(__file__).with_name('game_lab.py')
    for scene in args.scenes:
        expected=None
        for turn in range(1,args.rounds+1):
            for order,variant in enumerate(ORDERS[(turn-1)%len(ORDERS)],1):
                name=f'{args.label}-{scene}-{turn}-{variant}'
                folder=args.out/name
                if not folder.exists():
                    cmd=[sys.executable,'-X','utf8',exe,args.game,folder,variant,
                         '--warm-backend','--mode','darkrp' if scene=='darkrp' else 'sandbox',
                         '--scene','empty' if scene in ('darkrp','qhd','rejoin','dedicated') else ('lua' if scene=='addon' else scene),
                         '--duration',str(args.duration),'--warm',str(args.warm),'--order',str(order)]
                    if variant!='stock':cmd.extend(['--package',pkgs[variant]])
                    if scene=='addon': cmd.append('--addon')
                    if scene in ('rejoin','dedicated'): cmd.append('--reconnect')
                    if scene=='dedicated':
                        if not args.server: raise ValueError('Specify the marked local server root')
                        cmd.extend(['--server',args.server])
                    if scene=='qhd':cmd.append('--qhd')
                    if args.capture:cmd.append('--capture')
                    print(time.strftime('%H:%M:%S'),name,flush=True)
                    folder.parent.mkdir(exist_ok=True,parents=True)
                    child=sp.run(cmd,stdout=sp.PIPE,stderr=sp.STDOUT,text=True,encoding='utf8')
                    if child.returncode:
                        print(child.stdout,flush=True)
                        raise SystemExit(child.returncode)
                row,signature=read(folder)
                meta=json.loads((folder/'run.json').read_text())
                if meta['order']!=order or meta['duration']!=args.duration or meta['warm']!=args.warm or meta.get('dll')!=builds.get(variant):
                    raise ValueError(f'Unexpected settings or stale package in {folder}')
                if expected is None:expected=signature
                if signature!=expected:
                    raise ValueError(f'Unmatched scene in {folder}: {signature} / {expected}')
                print(f"{name} {row['avg']:.1f} fps, 1% low {row['low1']:.1f}, p99 {row['p99']:.3f} ms",flush=True)
if __name__=='__main__':main()
