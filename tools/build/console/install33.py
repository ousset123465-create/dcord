import sys, os, hashlib
sys.path.insert(0, os.environ["DCORD_INSTALLER_DIR"])  # <INSTALLER-DIR>: holds fsc2.py (maintainer-local, not part of this repo)
from fsc2 import C
STAGE=os.environ["DCORD_INSTALL_SET"]  # <OUTPUT-DIR>/install-set
APP="/data/homebrew/PPSA99072"; BAK="/data/PPSA99072.bak-pre-ovl33"
SKIP={"control.key"}  # fsd2 refuses 'control.key' paths; never copied, never overwritten
c=C()
def ls(p):
    out=[]
    for l in c.cmd("LS "+p,binary=True).decode().splitlines():
        t,sz,n=l.split(" ",2)
        if n in (".",".."): continue
        out.append((t,int(sz),n))
    return out
def walk(p,rel=""):
    for t,sz,n in ls(p):
        r=rel+"/"+n if rel else n
        if t=="d": yield from walk(p+"/"+n,r)
        elif n not in SKIP: yield r,sz
def dirs(p,rel=""):
    for t,sz,n in ls(p):
        if t=="d":
            r=rel+"/"+n if rel else n; yield r; yield from dirs(p+"/"+n,r)
mode=sys.argv[1]
if mode=="backup":
    try: ls(BAK); print("backup dir exists, abort"); sys.exit(1)
    except RuntimeError: pass
    src=sorted(walk(APP)); print("source files",len(src),"bytes",sum(s for _,s in src))
    c.cmd("MKD "+BAK)
    for d in dirs(APP): c.cmd(f"MKD {BAK}/{d}")
    for r,_ in src: c.cmd(f"CP {APP}/{r} {BAK}/{r}")
    bk=sorted(walk(BAK)); print("backup files",len(bk),"bytes",sum(s for _,s in bk))
    assert src==bk, "backup listing mismatch"
    # hash verify every file
    for r,_ in src:
        a=c.cmd(f"HASH {APP}/{r}"); b=c.cmd(f"HASH {BAK}/{r}")
        assert a==b,("hash mismatch",r)
    print("BACKUP VERIFIED count+bytes+per-file sha256 (control.key excluded: refused by fsd2, left in place)")
elif mode=="backup-resume":
    # ovl33: the first backup run lost its fsd2 connection mid-copy (ConnectionResetError), leaving a partial BAK.
    # Resume: create missing dirs, copy only files missing from BAK or whose hash differs (inside BAK only), then
    # the same full verification as "backup". Nothing outside BAK is written; nothing is deleted.
    src=sorted(walk(APP)); print("source files",len(src),"bytes",sum(s for _,s in src))
    have=set(dirs(BAK))
    for d in dirs(APP):
        if d not in have: c.cmd(f"MKD {BAK}/{d}")
    copied=0
    for r,_ in src:
        a=c.cmd(f"HASH {APP}/{r}")
        try: b=c.cmd(f"HASH {BAK}/{r}")
        except RuntimeError: b=None
        if a!=b: c.cmd(f"CP {APP}/{r} {BAK}/{r}"); copied+=1
    print("resume copied",copied,"files")
    bk=sorted(walk(BAK)); print("backup files",len(bk),"bytes",sum(s for _,s in bk))
    assert src==bk, "backup listing mismatch"
    for r,_ in src:
        a=c.cmd(f"HASH {APP}/{r}"); b=c.cmd(f"HASH {BAK}/{r}")
        assert a==b,("hash mismatch",r)
    print("BACKUP VERIFIED count+bytes+per-file sha256 (control.key excluded: refused by fsd2, left in place)")
elif mode=="install":
    files=[]
    for root,_,fs in os.walk(os.path.join(STAGE,"PPSA99072")):
        for f in fs:
            p=os.path.join(root,f); files.append((os.path.relpath(p,os.path.join(STAGE,"PPSA99072")).replace("\\","/"),p))
    files.sort(); done=[]; skipped=[]
    existing_dirs=set(dirs(APP))
    need=sorted({"/".join(r.split("/")[:i]) for r,_ in files for i in range(1,len(r.split("/")))})
    try:
        for d in need: c.cmd(f"MKD {APP}/{d}")
        for r,p in files:
            d=open(p,"rb").read(); h=hashlib.sha256(d).hexdigest(); dst=f"{APP}/{r}"; new=dst+".new"
            try:
                if c.cmd(f"HASH {dst}").split()==[h,str(len(d))]: skipped.append(r); continue
            except RuntimeError: pass
            c.cmd(f"OPEN {new}")
            for i in range(0,len(d),262144):
                ch=d[i:i+262144]; c.cmd(f"WRITE {len(ch)}",ch)
            c.cmd("CLOSE")
            if c.cmd(f"HASH {new}").split()!=[h,str(len(d))]: raise RuntimeError("staged mismatch "+r)
            c.cmd(f"MV {new} {dst}"); done.append(r)
            if c.cmd(f"HASH {dst}").split()!=[h,str(len(d))]: raise RuntimeError("readback mismatch "+r)
        print("INSTALLED",len(done),"changed files uploaded,",len(skipped),"unchanged skipped, of",len(files))
    except Exception as e:
        print("FAILURE",e,"-> restoring from backup")
        for r,_ in sorted(walk(BAK)): c.cmd(f"CP {BAK}/{r} {APP}/{r}")
        sys.exit(3)
