#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Fetch ru/ja/zh-cn translations for netfs-share UI strings via MyMemory."""
import json, time, urllib.request, urllib.parse, os, sys

NEED = [
"Browse…","Cannot open folder","Choose the folder to share","clients",
"Files","Folder","Image","optional","Parent folder","Read & write",
"Refresh","Share","Start sharing","Stopped","Running","Stop sharing",
"This folder is empty","Traffic","transferred",
]
LANGS = {"ru":"ru-RU","ja":"ja-JP","zh-cn":"zh-CN"}

def tr(text, target):
    q = urllib.parse.quote(text)
    url = ("https://api.mymemory.translated.net/get?q=%s&langpair=en|%s"
           % (q, target))
    with urllib.request.urlopen(url, timeout=20) as r:
        d = json.load(r)
    return d["responseData"]["translatedText"]

out = {}
for lang, target in LANGS.items():
    out[lang] = {}
    for s in NEED:
        try:
            out[lang][s] = tr(s, target)
        except Exception as e:
            out[lang][s] = ""
            print("ERR", lang, s, e, file=sys.stderr)
        time.sleep(0.4)
    print(lang, "done")

json.dump(out, open("/tmp/i18n_fetched.json","w"), ensure_ascii=False, indent=2)
print(json.dumps(out, ensure_ascii=False, indent=2))
