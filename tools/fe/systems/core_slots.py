#!/usr/bin/env python3
"""Reads the CONF_STR of MiSTer cores and prints what Frontier needs for a systems.ini entry:
the name of the games folder (first word of the CONF_STR, as the MiSTer's HomeDir) and the file ("F")
and disk image ("S") entries of the main page of the OSD, which an MGL can reach.
Reuses check_conf.py (repository lookup, CONF_STR parser). Needs gh (authenticated).
Usage: core_slots.py --cores cores.json [--category _Computer] [--only NAME ...] [--json out.json]
  cores.json: {"_Computer": ["Archie", ...], ...} (the cores that are not in systems.ini yet)"""
import argparse, json, re, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_conf as cc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cores', required=True)
    ap.add_argument('--category')
    ap.add_argument('--only', nargs='*')
    ap.add_argument('--json')
    args = ap.parse_args()
    cores = json.load(open(args.cores))

    repos, page = [], 1
    while True:
        r = cc.gh('orgs/MiSTer-devel/repos?per_page=100&page=%d' % page)
        if not r:
            break
        repos += [x['name'] for x in r]
        page += 1
    by_norm = {}
    for r in repos:
        by_norm.setdefault(cc.norm(r), r)

    report = {}
    for cat, names in cores.items():
        if args.category and cat != args.category:
            continue
        for name in names:
            if args.only and name.lower() not in [o.lower() for o in args.only]:
                continue
            repo = by_norm.get(cc.norm(name))
            if not repo:
                # Sun-2 -> Sun-2 repos named "Sun2" etc.; try without the variant suffix
                base = re.sub(r'(_?\d+mhz|_?\d+)$', '', name, flags=re.I)
                repo = by_norm.get(cc.norm(base))
            if not repo:
                print('%-26s no repository' % name)
                report[cat + '/' + name] = {'repo': None}
                continue
            info = cc.gh('repos/MiSTer-devel/%s' % repo)
            branch = (info or {}).get('default_branch', 'master')
            files = cc.gh('repos/MiSTer-devel/%s/contents/' % repo) or []
            svs = [f['name'] for f in files if f['name'].endswith('.sv')]
            text = None
            for sv in sorted(svs, key=lambda n: (cc.norm(n[:-3]) != cc.norm(name), n)):
                t = cc.raw(repo, branch, sv)
                if t and 'CONF_STR' in t:
                    text = t
                    break
            if text is None:
                print('%-26s %s: no CONF_STR (%s)' % (name, repo, ' '.join(svs)))
                report[cat + '/' + name] = {'repo': repo, 'conf': None}
                continue
            m = re.search(r'CONF_STR\s*=\s*\{?\s*"([^";]*)', text)
            folder = m.group(1).strip() if m else '?'
            ent = [e for e in cc.conf_entries(text) if not e[5]]
            sub = [e for e in cc.conf_entries(text) if e[5]]
            report[cat + '/' + name] = {'repo': repo, 'folder': folder,
                                        'entries': [[e[0], e[1], e[2], e[3], e[4]] for e in ent],
                                        'page_entries': [[e[0], e[1], e[2], e[4]] for e in sub]}
            print('%-26s %-22s folder=%-18s %s' % (name, repo, folder,
                  '  '.join('%s%d:%s' % (e[0].upper(), e[1], '/'.join(e[2])) for e in ent) or '(no file entries)'))
    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=1), encoding='utf-8')


if __name__ == '__main__':
    main()
