import sys,hashlib,os
sys.path.insert(0, os.environ["DCORD_INSTALLER_DIR"])  # <INSTALLER-DIR>: holds fsc2.py (maintainer-local, not part of this repo)
from fsc2 import C
c=C(); S=os.path.join(os.environ["DCORD_INSTALL_SET"],"PPSA99072")
A="/data/homebrew/PPSA99072"
bad=0;n=0
for root,_,fs in os.walk(S):
    for f in fs:
        p=os.path.join(root,f); r=os.path.relpath(p,S).replace("\\","/"); d=open(p,"rb").read()
        h=c.cmd(f"HASH {A}/{r}").split(); ok=h==[hashlib.sha256(d).hexdigest(),str(len(d))]; n+=1
        if not ok: bad+=1; print("MISMATCH",r)
        if r in("version.txt","assets/dcord.elf","assets/dcord-overlay.elf","assets/dcord-overlay-restart.elf","assets/dcord-capture.elf","assets/controller-audio.elf","eboot.bin","assets/ps5-discord.elf","assets/BUILD-ID"): print(("OK " if ok else "BAD"),r,h[0],h[1])
print("files",n,"mismatches",bad)
print(c.cmd(f"READ {A}/version.txt",binary=True).decode().strip())
def walk(p,rel=""):
    for l in c.cmd("LS "+p,binary=True).decode().splitlines():
        t,sz,nm=l.split(" ",2)
        if nm in(".",".."):continue
        if t=="d": yield from walk(p+"/"+nm,rel+nm+"/")
        else: yield rel+nm
loc={os.path.relpath(os.path.join(r,f),S).replace("\\","/") for r,_,fs in os.walk(S) for f in fs}
print("console-only extras:",sorted(set(walk(A))-loc))
CAP="420ef40f718044c05ca73def9c1aa2dce9c7471ce48d8394ce8b37020e212670"  # path-free capture helper pin
h=c.cmd(f"HASH {A}/assets/dcord-capture.elf").split()[0]
print("console capture helper:",h,"== pin" if h==CAP else "!= pin "+CAP)
print("console assets/BUILD-ID:", c.cmd(f"READ {A}/assets/BUILD-ID",binary=True).decode().strip().replace("\n"," | "))
