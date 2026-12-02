#!/usr/bin/env python3
# merge_goldens.py <base golden dir> <new golden dir (full seed)> <out dir> <shot>...: out = base with the named shots taken from new
import json, os, shutil, sys
base, new, out, shots = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
os.makedirs(out, exist_ok=False)
mb, mn = json.load(open(base + '/manifest.json')), json.load(open(new + '/manifest.json'))
nb, nn = json.load(open(base + '/noise.json')), json.load(open(new + '/noise.json'))
for f in os.listdir(base):
    if f.endswith('.png') and f.split('.')[0] not in shots: shutil.copyfile(os.path.join(base, f), os.path.join(out, f))
for s in shots:
    assert s in mn['shots'], s
    for f in os.listdir(new):
        if f.endswith('.png') and f.split('.')[0] == s: shutil.copyfile(os.path.join(new, f), os.path.join(out, f))
    mb['shots'][s] = mn['shots'][s]; nb[s] = nn[s]
mb['note'] = (mb.get('note', '') + ' | shots %s from %s (%s)' % (','.join(shots), mn['rev'], mn['made'])).strip(' |')
mb['rev'] = mb['rev']
mb.setdefault('partial', {}).update({s: mn['rev'] for s in shots})
json.dump(mb, open(out + '/manifest.json', 'w'), indent=1); json.dump(nb, open(out + '/noise.json', 'w'))
print('merged', len(shots), 'shots into', out)
