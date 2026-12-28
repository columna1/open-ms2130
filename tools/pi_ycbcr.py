#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make a Raspberry Pi 5 send YCbCr on HDMI-A-1 (runs on the Pi, as root).

    pi_ycbcr.py 444|422 601|709     pi_ycbcr.py rgb full|limited     pi_ycbcr.py dump

The Pi's driver sends RGB in every mode tried, so this writes the colour converter and the AVI
InfoFrame registers directly (/dev/mem, values as in the driver's vc4_hdmi.c). Use it while
tools/pi_kms_pattern.py shows a pattern; the next mode set puts the driver's values back.
"""
import mmap,os,struct,sys,time
f=os.open('/dev/mem',os.O_RDWR|os.O_SYNC); m=mmap.mmap(f,0x4000,offset=0x107c700000)
R=lambda a:struct.unpack('<I',m[a:a+4])[0]
def W(a,v): m[a:a+4]=struct.pack('<I',v&0xffffffff)
CSC,DVP,HD,PK=0x100,0x1000,0x1400,0x3800
if sys.argv[1]=='dump':
    print('CSC',' '.join('%08x'%R(CSC+i) for i in range(0,0x30,4)),'IF %08x XBAR %08x CFG %08x'%(R(DVP+0xf0),R(DVP+0xf4),R(HD+0xc4)));
    print('AVI',' '.join('%08x'%R(PK+0x48+i) for i in range(0,36,4))); sys.exit()
fmt,mat=sys.argv[1],sys.argv[2]
kr,kb=(.299,.114) if mat=='601' else (.2126,.0722); kg=1-kr-kb; y=219/255; c=224/255
q=lambda v:round(v*8192)&0xffff
rows={'y':[kr*y,kg*y,kb*y],'u':[-kr/(2-2*kb)*c,-kg/(2-2*kb)*c,.5*c],'v':[.5*c,-kg/(2-2*kr)*c,-kb/(2-2*kr)*c]}
C={k:[q(x) for x in v]+[0x400 if k=='y' else 0x2000] for k,v in rows.items()}
if fmt=='rgb': M=[[0x2000,0,0,0],[0,0x2000,0,0],[0,0,0x2000,0]] if mat=='full' else [[0x1b80,0,0,0x400],[0,0x1b80,0,0x400],[0,0,0x1b80,0x400]]
elif fmt=='444': M=[C['u'],C['v'],C['y']]
else: M=[C['y'],C['u'],C['v']]
for i,r in enumerate(M): W(CSC+4+8*i,r[1]<<16|r[0]); W(CSC+8+8*i,r[3]<<16|r[2])
W(DVP+0xf0,(2<<2) if fmt=='422' else 0); W(DVP+0xf4,0x354021 if fmt=='rgb' else 0x543210)
W(CSC+0x2c,(2<<6) if fmt=='422' else 0); W(CSC,7|((3<<4|1<<6|1<<3) if fmt=='422' else 0))
b=[]
for i in range(0,16,8): a,d=R(PK+0x48+i),R(PK+0x4c+i); b+=[a&255,a>>8&255,a>>16&255,d&255,d>>8&255,d>>16&255,d>>24]
n=4+b[2]; b=(b+[0]*7)[:max(n,14)]
b[4]=b[4]&0x9f|{'rgb':0,'422':1,'444':2}[fmt]<<5; b[5]=b[5]&0x3f|(0 if fmt=='rgb' else 1 if mat=='601' else 2)<<6
b[6]=b[6]&0xf3|(0 if fmt!='rgb' else 8 if mat=='full' else 4)
b[3]=0; b[3]=-sum(b)&255
W(HD+0xc4,R(HD+0xc4)&~4); time.sleep(.05)
for i in range(0,14,7): W(PK+0x48+i//7*8,b[i]|b[i+1]<<8|b[i+2]<<16); W(PK+0x4c+i//7*8,b[i+3]|b[i+4]<<8|b[i+5]<<16|b[i+6]<<24)
W(HD+0xc4,R(HD+0xc4)|4); print('ok',fmt,mat,bytes(b).hex())
