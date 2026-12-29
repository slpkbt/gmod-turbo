"""Compute raw per-run metrics and medians. No trimming or synthetic samples."""
import argparse, csv, json, math, statistics
from pathlib import Path

def fps(ms):
    return 1000*len(ms)/math.fsum(ms)

def metrics(seq):
    v=sorted(seq)
    if not len(v) or any(not math.isfinite(n) or n<=0 for n in v):
        raise ValueError('bad frame interval')
    def upper(q): return v[math.ceil(len(v)*q)-1]
    return dict(n=len(v),seconds=math.fsum(v)/1000,avg=fps(v),low1=fps(v[-math.ceil(.01*len(v)):]),
                low01=fps(v[-math.ceil(.001*len(v)):]),p50=statistics.median(v),p95=upper(.95),
                p99=upper(.99),p999=upper(.999),peak=v[-1],stdev=statistics.pstdev(v),
                **{'over'+str(t):sum(x>t for x in v) for t in [16.67,33.33,50,100,250]})

def read(folder):
    meta=json.loads((folder/'run.json').read_text())
    result=json.loads((folder/'frames.json').read_text())
    raw=meta['events']
    stamps={k:float(s) for k,_,s in raw}
    observed={k:t for k,t,_ in raw}
    if meta['exit']!=0 or 'complete' not in stamps:
        raise ValueError(f'Failed run {folder}')
    request=stamps.get('reconnect',stamps.get('changelevel',stamps['map_request']))
    stages=dict(window=meta.get('window'),menu_lua=observed['menu_lua'],menu_dom=observed['menu_dom'],
                map_to_lua=stamps['client_lua']-request,lua_to_entities=stamps['entities']-stamps['client_lua'],
                to_world=stamps['first_render']-request,process_to_world=observed['first_render'])
    proc=meta['process']
    stages.update(cpu=proc[-1][1]+proc[-1][2],peak_wset_mib=max(p[4] for p in proc)/2**20,
                  peak_private_mib=max(p[5] for p in proc)/2**20,read_mib=proc[-1][6]/2**20,
                  write_mib=proc[-1][7]/2**20,threads=max(p[8] for p in proc),lua_kib=result['lua_kib'])
    frame=metrics(result['ms'])
    if abs(frame['seconds']-meta['duration'])>0.3:
        raise ValueError('Sample duration outside tolerance')
    # The first two historical, empty listen-server series predate scene tags.
    if meta['test'].startswith(('baseline-','backend-')):
        meta.setdefault('source','listen')
        meta.setdefault('scene','empty')
    stages['input_ready']=stamps.get('input_command',float('nan'))-request
    if result.get('mode','sandbox')!=meta.get('gamemode','sandbox'): raise ValueError('Gamemode mismatch')
    signature=(result.get('mode','sandbox'),meta['source'],meta['scene'],result['entities'],result['map'],result['w'],result['h'],result['pos'],result['angles'],meta['duration'],meta['warm'],
               tuple(sorted((k,v) for k,v in result['cv'].items() if k not in ('mat_queue_mode','gmod_mcore_test'))))
    variant=meta['variant']+''.join(f'/{k}={v}' for k,v in sorted(meta.get('overrides',[])))
    return dict(test=meta['test'],variant=variant,**stages,**frame),signature

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('runs',nargs='+',type=Path)
    parser.add_argument('--csv',type=Path)
    args=parser.parse_args()
    rows=[]
    groups={}
    view=None
    for folder in sorted(args.runs):
        row,key=read(folder)
        if view is None: view=key
        if key!=view: raise ValueError(f'Unmatched map, camera, timing or graphics in {folder}: {view} {key}')
        rows.append(row)
        groups.setdefault(row['variant'],[]).append(row)
    if args.csv:
        with args.csv.open('w',newline='') as out:
            w=csv.DictWriter(out,list(rows[0]))
            w.writeheader()
            w.writerows(rows)
    for variant,runs in groups.items():
        print(variant,len(runs),'runs')
        for k in ('avg','low1','low01','p50','p95','p99','p999','over16.67','over33.33','over50','over100','over250',
                  'window','menu_dom','to_world','cpu','peak_wset_mib'):
            v=[r[k] for r in runs]
            print(f'{k}: {statistics.median(v):.3f} [{min(v):.3f}..{max(v):.3f}]')
if __name__=='__main__': main()
