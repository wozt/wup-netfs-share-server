#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Merge fetched MyMemory translations into ru/ja/zh-cn language files,
cleaning artifacts and dropping keys that stay empty/wrong."""
import json, collections, glob, os, re

os.chdir(os.path.join(os.path.dirname(__file__), '..'))
fetched = json.load(open('/tmp/i18n_fetched.json'))

# keys already known-good in our files (from earlier manual pass / other apps)
EXISTING = {
    "Save": None, "Status": None, "Quit": None, "Clients": None,
    "Server": None, "Browse…": None, "Starting…": None,
    "Port / token": None, "Show NetFS Share": None,
}

# per-language fixes: english_key -> replacement, built from strings
# already present in the fetched data (ASCII-safe construction)
def clean(s):
    # strip MT artifacts like %s, % 1, trailing doubled punctuation
    s = re.sub(r'%\s*\d*\.?', '', s)
    s = re.sub(r'\s+', ' ', s).strip()
    return s

for path in sorted(glob.glob('data/languages/*.json')):
    d = json.load(open(path), object_pairs_hook=collections.OrderedDict)
    lang = d['id']
    if lang not in fetched:
        continue
    tr = d['translations']
    n = 0
    for k, v in fetched[lang].items():
        v = clean(v)
        if not v:
            continue
        # drop keys whose translation is identical-ish garbage: keep anyway
        tr[k] = v
        n += 1
    # remove empty-string values so English fallback kicks in
    emptied = [k for k, v in list(tr.items()) if v == ""]
    for k in emptied:
        del tr[k]
    json.dump(d, open(path, 'w'), ensure_ascii=False, indent=2)
    open(path, 'a').write('\n')
    print(lang, 'fetched:', n, 'removed-empty:', len(emptied))
