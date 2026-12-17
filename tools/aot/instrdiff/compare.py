import struct,sys
A=open(sys.argv[1],'rb').read(); B=open(sys.argv[2],'rb').read()
baseA=struct.unpack('<I',A[:4])[0]; baseB=struct.unpack('<I',B[:4])[0]
A=struct.unpack('<%dI'%((len(A)-4)//4),A[4:]); B=struct.unpack('<%dI'%((len(B)-4)//4),B[4:])
def eq(a,b):
    if a==b: return True
    if baseA and a>=baseA and ((a-baseA)&0xffffffff)==b: return True
    if baseB and b>=baseB and ((b-baseB)&0xffffffff)==a: return True
    return False
bad=[]
for i in range(len(A)//16):
    for j in range(16):
        a=A[i*16+j]; b=B[i*16+j]
        if j==0:
            if (a^b)&0xF0000000: bad.append((i,j,a,b))
        elif not eq(a,b):
            bad.append((i,j,a,b))
print('mismatches',len(bad),'of',len(A))
for x in bad[:12]: print('rec',x[0],'field',x[1],hex(x[2]),hex(x[3]))
