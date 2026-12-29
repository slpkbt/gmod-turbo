"""Export allowlisted, de-identified frame intervals. Require a byte-for-byte report round trip."""
import argparse
import csv
import gzip
import json
import math
import re
import tempfile
from pathlib import Path

from compare_scenes import NAME, VARIANTS, collect, report, load, write_report, check, read_run

def numeric(data):
    if isinstance(data, list):
        return [numeric(v) for v in data]
    check(type(data) in (float,int) and math.isfinite(data), 'expected numeric data')
    return data

def fixed(value, pattern):
    check(re.fullmatch(pattern,value) is not None,'unexpected field')
    return value

def export(folder, *, historical=False):
    src=load(folder/'run.json')
    keep=('test','variant','mode','duration','warm','order','gamemode','scene','source','cache','capture',
          'changelevel','reconnect','window','wall','exit','video','ini','dll','overrides','fixtures','session')
    info={k:src[k] for k in keep if k in src}
    check(NAME.fullmatch(info['test']) and info['test']==folder.name,'unexpected run name')
    check(info['variant'] in ('stock','v630','v700') and not info.get('overrides'),'unexpected variant')
    for key in ('mode','gamemode','scene','source','cache','video'):
        if key in info:fixed(info[key],r'[a-z0-9-]{1,24}')
    for key in ('ini','dll'):
        if key in info:fixed(info[key],r'[a-f0-9]{64}')
    for k,v in info['fixtures'].items():
        fixed(k,r'[a-z_0-9.-]{1,32}')
        fixed(v,r'[a-f0-9]{64}')
    session = info.get('session', [])
    for timestamp, state in session:
        numeric(timestamp)
        check(state in ('unlocked','locked'), 'invalid session')
    check(historical or len(session)==1, 'unknown or mixed session')
    info['command']=[fixed(s,r'[-+a-zA-Z_0-9.]{1,40}') for s in src['command']]
    if '-ip' in info['command']:
        n=info['command'].index('-ip')+1
        check(info['command'][n]=='127.0.0.1','expected loopback only')
        info['command'][n]='loopback'
    info['events']=[[fixed(k,r'[a-z_]{1,30}'),numeric(t),float(stamp)] for k,t,stamp in src['events']]
    info['process']=numeric(src['process'])
    ids={}
    info['thread_samples']=[[numeric(t),ids.setdefault(i,len(ids)),numeric(cpu),numeric(total)]
                            for t,i,cpu,total in src.get('thread_samples',[])]
    result={'run.json':info}
    for name in ('first.json','frames.json'):
        if not (folder/name).is_file():continue
        f=load(folder/name)
        data={k:numeric(f[k]) for k in ('entities','ms','warm_ms','lua_kib','w','h')}
        data['mode']=fixed(f['mode'],r'sandbox|darkrp')
        data['map']=fixed(f['map'],r'gm_construct|gm_flatgrass')
        for k in ('pos','angles'): data[k]=fixed(f[k],r'[0-9. -]{1,64}')
        data['cv']={fixed(k,r'[a-zA-Z_0-9]{1,40}'):fixed(v,r'(?:[-0-9.]{1,25}|all|none|maponly|nosounds)') for k,v in f['cv'].items()}
        result[name]=data
    return result

def unpack(file, folder):
    with gzip.open(file,'rt',encoding='utf-8') as stream:
        for line in stream:
            row=json.loads(line)
            name=row['run.json']['test']
            check(NAME.fullmatch(name),'invalid run name')
            target=folder/name
            target.mkdir()
            for f,data in row.items():
                check(f in ('run.json','first.json','frames.json'),'invalid record')
                (target/f).write_text(json.dumps(data),encoding='utf8')

def export_rc(raw, out, target):
    """Partition only the archived RC series, using session traces before reading FPS."""
    scenes = ('darkrp', 'empty', 'lua', 'npc', 'physics', 'props', 'qhd')
    rounds = [(s, n) for s in scenes for n in range(1, 7)]
    expected = {f'final-{s}-{n}-{v}' for s, n in rounds for v in VARIANTS}
    check({p.name for p in raw.glob('final-*') if p.is_dir()} == expected,
          'expected the complete historical RC series (126 runs)')
    groups, index = {}, []
    with gzip.GzipFile(str(out/'runs.jsonl.gz'), 'wb', mtime=0) as accepted, \
         gzip.GzipFile(str(out/'excluded.jsonl.gz'), 'wb', mtime=0) as excluded:
        for scene, number in rounds:
            folders = [raw/f'final-{scene}-{number}-{v}' for v in VARIANTS]
            rows = [export(p, historical=True) for p in folders]
            sessions = ['>'.join(state for _, state in row['run.json'].get('session', []))
                        or 'unknown' for row in rows]
            reason = ''
            if any('>' in value for value in sessions):
                reason = 'session changed during run'
            elif len(set(sessions)) != 1:
                reason = 'session mismatch within round'
            else:
                label = scene + ('-locked' if sessions[0] == 'locked' else '')
                group = groups.setdefault(label, {})
                new_round = len(group)//3 + 1
            for folder, variant, row, trace in zip(folders, VARIANTS, rows, sessions):
                name = folder.name
                if not reason:
                    group[new_round, variant] = read_run(folder, variant)
                    name = f'final-{label}-{new_round}-{variant}'
                    row['run.json']['test'] = name
                stream = excluded if reason else accepted
                stream.write((json.dumps(row, separators=(',', ':'), allow_nan=False)+'\n').encode())
                index.append((folder.name, Path(stream.name).name, name, trace, reason))
    unpack(out/'runs.jsonl.gz', target)
    check(report(collect(target)) == report(groups), 'Report changed during de-identification')
    with (out/'index.csv').open('w', newline='', encoding='utf8') as f:
        writer = csv.writer(f)
        writer.writerow(('original_id','archive','archived_id','session','excluded_reason'))
        writer.writerows(index)


def run():
    parser=argparse.ArgumentParser()
    parser.add_argument('raw',type=Path,help='Directory of private final runs, or a public runs.jsonl.gz file')
    parser.add_argument('out',type=Path)
    parser.add_argument('--historical-rc', action='store_true',
                        help='Group the 126 archived 7.0 RC runs by session, retaining unknowns separately')
    a=parser.parse_args()
    a.out.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory() as scratch:
        target=Path(scratch)
        if a.historical_rc:
            export_rc(a.raw, a.out, target)
        elif a.raw.is_dir():
            original=report(collect(a.raw))
            output=a.out/'runs.jsonl.gz'
            with gzip.GzipFile(filename=str(output),mode='wb',mtime=0) as stream:
                for folder in sorted(a.raw.glob('final-*')):
                    if folder.is_dir():
                        stream.write((json.dumps(export(folder),separators=(',',':'),allow_nan=False)+'\n').encode())
            unpack(output,target)
            check(report(collect(target))==original,'Report changed during de-identification')
        else:unpack(a.raw,target)
        write_report(target,a.out)
        print('PASS',len(list(target.iterdir())),'runs')
if __name__=='__main__':run()
