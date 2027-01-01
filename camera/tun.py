import sys,struct,re
b=open(sys.argv[1],'rb').read(); want=sys.argv[2]
ns=struct.unpack('<I',b[0x90:0x94])
seg=[struct.unpack('<III',b[0xa0-8+4+4+12*i:][:12]) for i in range(5)]
# segments: (offset,size,type) starting at 0xa0-? ; print to check
seg=[struct.unpack('<III',b[0xa8-8+12*i:][:12]) for i in range(5)]
sym=seg[1]; ref=seg[2]; dat=seg[4]
def E(i): return struct.unpack('<IIII',b[ref[0]+16*i:][:16])
def blob(i): _,o,s,_2=E(i); return b[dat[0]+o:][:s]
def f(d): return [round(x,4) for x in struct.unpack('<%df'%(len(d)//4),d[:len(d)//4*4])]
def u(d): return struct.unpack('<%dI'%(len(d)//4),d[:len(d)//4*4])
if __name__=='__main__':
    print([tuple(map(hex,s)) for s in seg])
    n=sym[1]//0x3c
    for i in range(n):
        h=b[sym[0]+0x3c*i:][:0x3c]; nm=h[4:36].split(b'\0')[0].decode('latin1')
        if re.search(want,nm):
            t=struct.unpack('<6I',h[36:]); d=b[dat[0]+t[3]:][:t[4]]
            print(i,nm,t,'W',u(d)[:40])
            if len(sys.argv)>3: print('   F',f(d)[:40])
