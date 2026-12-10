#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Second-pass targeted MyMemory fetches for weak translations.
Saves ALL matches so we can pick the best candidate."""
import json, time, urllib.request, urllib.parse, sys

JOBS = {
    "ru": {
        "Parent folder": "parent directory",
        "Port / token": "port and token",
        "Refresh": "reload",
        "Start sharing": "start sharing",
        "Stop sharing": "stop sharing",
        "Show NetFS Share": "show NetFS Share",
        "Starting…": "starting",
        "Share": "shared folder",
    },
    "ja": {
        "Port / token": "port and token",
        "Refresh": "reload",
        "Running": "in progress",
        "Traffic": "network traffic",
        "Stopped": "halted",
        "Show NetFS Share": "show NetFS Share",
        "transferred": "data transferred",
        "Read & write": "read and write access",
    },
    "zh-cn": {
        "Port / token": "port and token",
        "Refresh": "reload",
        "Image": "picture",
        "Start sharing": "begin sharing",
        "Show NetFS Share": "show NetFS Share",
        "Starting…": "starting up",
        "transferred": "data transferred",
    },
}
TARGET = {"ru":"ru-RU","ja":"ja-JP","zh-cn":"zh-CN"}

def fetch(text, target):
    q = urllib.parse.quote(text)
    url = ("https://api.mymemory.translated.net/get?q=%s&langpair=en|%s"
           % (q, target))
    with urllib.request.urlopen(url, timeout=20) as r:
        return json.load(r)

out = {}
for lang, jobs in JOBS.items():
    out[lang] = {}
    for key, query in jobs.items():
        try:
            d = fetch(query, TARGET[lang])
            cands = []
            for m in d.get("matches", [])[:5]:
                cands.append({"t": m.get("translation"), "q": m.get("quality")})
            out[lang][key] = {"query": query,
                              "best": d["responseData"]["translatedText"],
                              "cands": cands}
        except Exception as e:
            out[lang][key] = {"error": str(e)}
            print("ERR", lang, key, e, file=sys.stderr)
        time.sleep(0.4)
    print(lang, "done")

json.dump(out, open("/tmp/i18n_fetched2.json","w"),
          ensure_ascii=False, indent=2)
for lang in out:
    for k,v in out[lang].items():
        print(lang, k, "=>", v.get("best"), "|", [c["t"] for c in v.get("cands",[])])
