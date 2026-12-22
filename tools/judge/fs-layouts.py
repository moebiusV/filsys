#!/usr/bin/env python3
# SPDX-License-Identifier: ISC
# fs-layouts.py SRCDIR: the byte offset of every field of struct fs, struct cg and
# the inode and directory structs of FreeBSD, NetBSD and OpenBSD, taken by compiling
# their own headers, so that a tell is checked against the source, not read off by eye.
# SRCDIR holds freebsd.h, netbsd.h and openbsd.h (each system's sys/ufs/ffs/fs.h) and
# NAME-dinode.h, NAME-dir.h (sys/ufs/ufs/dinode.h and dir.h).  It writes
# SRCDIR/offsets-NAME.txt (struct fs) and offsets-NAME-STRUCT.txt: "field offset size".
# See TELLS.
import re,os,sys,subprocess
d=sys.argv[1]
pre='''#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef int64_t ufs_time_t; typedef int64_t ufs2_daddr_t; typedef int32_t ufs1_daddr_t; typedef int64_t time64_t;
typedef uint32_t u_int32_t; typedef uint64_t u_int64_t; typedef uint16_t u_int16_t; typedef uint8_t u_int8_t; typedef unsigned char u_char; typedef unsigned int u_int;
typedef int64_t daddr_t; typedef int32_t ino_t; typedef int64_t int64; 
'''
def block(txt,start_re):
    m=re.search(start_re,txt,re.M)
    if not m: return ''
    i=txt.index('{',m.start()); depth=0
    for j in range(i,len(txt)):
        if txt[j]=='{': depth+=1
        elif txt[j]=='}':
            depth-=1
            if depth==0: return txt[m.start():j+1]+';\n'
for b in ('freebsd','netbsd','openbsd'):
    t=open(f'{d}/{b}.h',errors='replace').read()
    defs=''.join(re.findall(r'^#\s*define\s+(?:MAXMNTLEN|MAXVOLLEN|NOCSPTRS|FSMAXSNAP|MAXCSBUFS|FS_MAXCONTIG|MAXFRAG)\b.*$\n',t,re.M)).replace('\\\n','')
    csum=block(t,r'^struct\s+csum\s*\{')
    cst=block(t,r'^struct\s+csum_total\s*\{')
    fs=block(t,r'^struct\s+fs\s*\{')
    # member names
    body=fs[fs.index('{')+1:fs.rindex('}')]
    body=re.sub(r'/\*.*?\*/','',body,flags=re.S)
    names=[]
    for stmt in body.split(';'):
        stmt=stmt.strip()
        if not stmt: continue
        m=re.search(r'(\w+)\s*(\[[^\]]*\])?\s*$',stmt)
        if m: names.append(m.group(1))
    src=pre+defs+'\n'+csum+cst+fs+'\nint main(void){\n'+''.join(f'printf("%s %zu %zu\\n","{n}",offsetof(struct fs,{n}),sizeof(((struct fs*)0)->{n}));\n' for n in names)+'printf("SIZEOF %zu\\n",sizeof(struct fs));return 0;}\n'
    c=f'{d}/offs-{b}.c'; open(c,'w').write(src)
    r=subprocess.run(['gcc','-w','-o',f'{d}/offs-{b}',c],capture_output=True,text=True)
    if r.returncode: print(b,'compile failed\n',r.stderr[:1500]); continue
    out=subprocess.run([f'{d}/offs-{b}'],capture_output=True,text=True).stdout
    open(f'{d}/offsets-{b}.txt','w').write(out)
    print(b,len(names),'fields;',out.splitlines()[-1])
d=sys.argv[1]
pre='''#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef int64_t ufs_time_t; typedef int64_t ufs2_daddr_t; typedef int32_t ufs1_daddr_t; typedef int32_t ufs_daddr_t;
typedef uint32_t u_int32_t; typedef uint64_t u_int64_t; typedef uint16_t u_int16_t; typedef uint8_t u_int8_t; typedef unsigned char u_char; typedef unsigned int u_int;
typedef uint32_t ino_t; typedef int32_t time32_t; typedef uint32_t uid_t; typedef uint32_t gid_t; typedef uint16_t mode_t; typedef int16_t nlink_t; typedef int64_t off_t; typedef int64_t time_t;
#define NDADDR 12
#define NIADDR 3
#define MAXFRAG 8
#define MAXMNTLEN 468
#define MAXVOLLEN 32
#define NXADDR 2
#define UFS_NDADDR 12
#define UFS_NIADDR 3
#define UFS_NXADDR 2
#define UFS_MAXNAMLEN 255
#define FFS_MAXNAMLEN 255
#define MAXNAMLEN 255
'''
def block(txt,start_re):
    m=re.search(start_re,txt,re.M)
    if not m: return ''
    i=txt.index('{',m.start()); depth=0
    for j in range(i,len(txt)):
        if txt[j]=='{': depth+=1
        elif txt[j]=='}':
            depth-=1
            if depth==0: return txt[m.start():j+1]+';\n'
want=[('fs','cg',r'^struct\s+cg\s*\{'),('dinode','ufs1_dinode',r'^struct\s+ufs1_dinode\s*\{'),('dinode','ufs2_dinode',r'^struct\s+ufs2_dinode\s*\{'),('dir','direct',r'^struct\s+direct\s*\{')]
for b in('freebsd','netbsd','openbsd'):
    for f,sn,rx in want:
        fn=f'{d}/{b}.h' if f=='fs' else f'{d}/{b}-{f}.h'
        t=open(fn,errors='replace').read()
        csum=block(open(f'{d}/{b}.h',errors='replace').read(),r'^struct\s+csum\s*\{')
        st=block(t,rx)
        if not st: print(b,sn,'not found'); continue
        body=re.sub(r'/\*.*?\*/','',st[st.index('{')+1:st.rindex('}')],flags=re.S)
        body=re.sub(r'^\s*#.*$','',body,flags=re.M)
        names=[]
        for stmt in body.split(';'):
            stmt=stmt.strip()
            if not stmt: continue
            m=re.search(r'(\w+)\s*(\[[^\]]*\])?\s*$',stmt)
            if m and not stmt.startswith('}'): names.append(m.group(1))
        # union members: skip (offset of union member names may compile anyway)
        src=pre+csum+st+'\nint main(void){\n'+''.join(f'printf("%s %zu %zu\\n","{n}",offsetof(struct {sn},{n}),sizeof(((struct {sn}*)0)->{n}));\n' for n in names)+f'printf("SIZEOF %zu\\n",sizeof(struct {sn}));return 0;}}\n'
        c=f'{d}/o2-{b}-{sn}.c'; open(c,'w').write(src)
        r=subprocess.run(['gcc','-w','-o',c[:-2],c],capture_output=True,text=True)
        if r.returncode:
            bad=set(re.findall(r"no member named .(\w+).",r.stderr))
            if bad:
                names=[n for n in names if n not in bad]
                src=pre+csum+st+'\nint main(void){\n'+''.join(f'printf("%s %zu %zu\\n","{n}",offsetof(struct {sn},{n}),sizeof(((struct {sn}*)0)->{n}));\n' for n in names)+f'printf("SIZEOF %zu\\n",sizeof(struct {sn}));return 0;}}\n'
                open(c,'w').write(src); r=subprocess.run(['gcc','-w','-o',c[:-2],c],capture_output=True,text=True)
        if r.returncode: print(b,sn,'FAILED',r.stderr[-300:].replace('\n',' ')); continue
        out=subprocess.run([c[:-2]],capture_output=True,text=True).stdout
        open(f'{d}/offsets-{b}-{sn}.txt','w').write(out); print(b,sn,out.splitlines()[-1])
