#!/usr/bin/env python3
# SPDX-License-Identifier: ISC
# tell-survey.py: VOLS=DIR python3 tell-survey.py.  Over the UFS volumes below DIR
# (a directory per system: names with openbsd, netbsd, dragonfly or judge-dg, and
# ghost, harden or midnight for FreeBSD's family), print each word of the superblock
# whose value differs between the systems, little-endian volumes only.  The candidates
# for the tells of TELLS; fs-layouts.py names the fields.
import os,struct,sys,collections
root=os.environ['VOLS']
cls_of=lambda p:('openbsd' if 'openbsd' in p else 'netbsd' if 'netbsd' in p else 'dragonfly' if 'dragonfly' in p or 'judge-dg' in p else 'freebsd' if any(x in p for x in('ghost','hardened','midnight')) else None)
rows=[]
for d,_,fs in os.walk(root):
  for f in fs:
    p=os.path.join(d,f)
    if not os.path.isfile(p) or os.path.islink(p) or os.path.getsize(p)<100000 or 'judge-ncyl' in p: continue
    c=cls_of(p)
    if not c: continue
    with open(p,'rb') as h:
      for loc,ed in ((8192,'ufs1'),(65536,'ufs2'),(0,'ufs1')):
        h.seek(loc); b=h.read(1536)
        if len(b)<1536: continue
        for e in '<>':
          m=struct.unpack(e+'I',b[1372:1376])[0]
          if (ed=='ufs1' and m==0x011954) or (ed=='ufs2' and m in(0x19540119,0x19012038)):
            rows.append((c,ed,e,f,p,b,loc)); break
        else: continue
        break
print(len(rows),'volumes')
for ed in('ufs1','ufs2'):
    print('=====',ed)
    sel=[r for r in rows if r[1]==ed and r[2]=='<']
    by=collections.defaultdict(list)
    for r in sel: by[r[0]].append(r)
    print({k:len(v) for k,v in by.items()})
    for off in range(0,1376,4):
        vals={c:set(struct.unpack('<I',r[5][off:off+4])[0] for r in v) for c,v in by.items()}
        if len(set(frozenset(s) for s in vals.values()))>1 and all(len(s)<=3 for s in vals.values()):
            print('%4d'%off,'  '.join('%s=%s'%(c[:3],','.join('%x'%x for x in sorted(s))) for c,s in sorted(vals.items())))
