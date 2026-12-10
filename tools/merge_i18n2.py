#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Apply second-pass translations + artifact fixes to ru/ja/zh-cn."""
import json, collections, glob, os, re

os.chdir(os.path.join(os.path.dirname(__file__), '..'))
f2 = json.load(open('/tmp/i18n_fetched2.json'))
f1 = json.load(open('/tmp/i18n_fetched.json'))
ELL = '…'

def pick(lang, key, idx=0):
    v = f2[lang][key]
    c = v.get('cands') or []
    if idx < len(c) and c[idx].get('t'):
        return c[idx]['t']
    return v.get('best', '')

def clean(s):
    s = re.sub(r'%\s*[sd0-9.]*', '', s)
    s = re.sub(r'\s+', ' ', s).strip()
    return s

UPD = {}

UPD['ru'] = {
    'Parent folder': pick('ru','Parent folder'),
    'Port / token': pick('ru','Port / token').replace(' и ', ' / ').capitalize(),
    'Refresh': pick('ru','Refresh').capitalize(),
    'Start sharing': pick('ru','Start sharing').capitalize(),
    'Stop sharing': pick('ru','Stop sharing').capitalize(),
    'Show NetFS Share': pick('ru','Show NetFS Share').capitalize(),
    'Starting' + ELL: pick('ru','Starting' + ELL, 1).capitalize(),
    'Share': pick('ru','Share', 1),
}
UPD['ja'] = {
    'Port / token': pick('ja','Port / token').replace('と', ' / '),
    'Refresh': pick('ja','Refresh'),
    'Running': pick('ja','Running', 2),
    'Traffic': pick('ja','Traffic'),
    'Stopped': pick('ja','Stopped'),
    'Show NetFS Share': pick('ja','Show NetFS Share'),
    'transferred': pick('ja','transferred', 1),
    'Read & write': pick('ja','Read & write'),
    'Cannot open folder': clean(f1['ja']['Cannot open folder'].replace('%s','')),
}
UPD['zh-cn'] = {
    'Port / token': pick('zh-cn','Port / token').replace('和', ' / '),
    'Refresh': pick('zh-cn','Refresh', 1),
    'Image': pick('zh-cn','Image'),
    'Show NetFS Share': pick('zh-cn','Show NetFS Share'),
    'Starting' + ELL: pick('zh-cn','Starting' + ELL),
    'transferred': pick('zh-cn','transferred', 1),
}

for path in sorted(glob.glob('data/languages/*.json')):
    d = json.load(open(path), object_pairs_hook=collections.OrderedDict)
    lang = d['id']
    if lang not in UPD:
        continue
    tr = d['translations']
    for k, v in UPD[lang].items():
        if v:
            tr[k] = v
    if lang == 'zh-cn':
        if 'Clients' in tr:
            tr['clients'] = tr['Clients']
        if 'Share' in tr and tr.get('Start sharing'):
            tr['Start sharing'] = tr['Start sharing'][:2] + tr['Share']
    if lang == 'ru' and tr.get('Read & write','').endswith('.'):
        tr['Read & write'] = tr['Read & write'][:-1]
    json.dump(d, open(path, 'w'), ensure_ascii=False, indent=2)
    open(path, 'a').write('\n')
    print(lang, 'ok')
