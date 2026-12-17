import sys
words=[]
for line in open(sys.argv[1]):
    line=line.strip()
    if line: words.append(int(line,16))

def base_safe(w):
    rd=(w>>12)&15; rn=(w>>16)&15; L=(w>>20)&1; space=(w>>25)&7
    if (w&0x0e000000)==0x0a000000: return False
    if (w&0x0ffffff0) in (0x012fff10,0x012fff30): return False
    if space==5 or space in (6,7): return False
    if rd==13 or rd==15: return False
    W=(w>>21)&1; P=(w>>24)&1
    if space==2 and W and rn==13: return False
    if space in (0,1):
        if space==0 and (w&0x80):
            if (w&0x0fc000f0)==0x00000090: return rd!=15
            if (w&0x0f8000f0)==0x00800090: return rd!=15 and rn!=15
            if (w&0x0e000090)==0x00000090 and (w&0x60) and (w&0x00400000):
                if rd==15 or (rn==13 and (w&0x00200000)): return False
                return True
            return False
        if (w&0x0fbf0fff)==0x010f0000: return False
        if (w&0x0fb0fff0)==0x0120f000: return False
        if (w&0x0ff000f0)==0x01200070: return False
        if (w&0x0fff0ff0)==0x016f0f10: return True
        return rd!=15
    if space==2:
        if rd==15: return False
        if not L and rn==15: return False
        if ((w>>24)&1) and ((w>>21)&1) and rd==rn: return False
        return True
    if space==3:
        return False   # handled by space3_safe
    if space==4:
        if w&0x8000: return False
        if w&0x00400000: return False          # S bit
        if (w>>21)&1 and (w&(1<<rn)): return False
        return True
    return False

def space3_safe(w):
    if (w>>25)&7 != 3: return False
    if w&0x10: return False                    # media family
    rd=(w>>12)&15; rn=(w>>16)&15; rm=w&15; L=(w>>20)&1
    P=(w>>24)&1; W=(w>>21)&1
    if rd==15 or rd==13: return False
    if rn==15 and not L: return False
    if rn==13 and ((not P) or W): return False
    if rn==rm or rm==15: return False
    return True

sel=[]
for w in words:
    if base_safe(w):
        sel.append((w,0))
    elif space3_safe(w):
        sel.append((w,3))
print('# selected',len(sel),'of',len(words),'out bytes',len(sel)*64,file=sys.stderr)

def setup(kind,w):
    s=[]
    s.append('movw r0, #0x2000'); s.append('movt r0, #0x0800')
    for r in range(1,13):
        s.append('add %s, r0, #0x%04x' % (['','r1','r2','r3','r4','r5','r6','r7','r8','r9','r10','r11','r12'][r], r*0x100))
    s.append('add lr, r0, #0x0d00')
    s.append('add sp, r0, #0x4000')
    if kind==3:
        rn=(w>>16)&15; rm=w&15
        names=['r0','r1','r2','r3','r4','r5','r6','r7','r8','r9','r10','r11','r12','sp','lr','pc']
        if rn != 15:
            s.append('movw %s, #0x2000' % names[rn])
            s.append('movt %s, #0x0800' % names[rn])
        s.append('mov %s, #0x40' % names[rm])
    return '\n'.join('\t'+x for x in s)

out=open(sys.argv[2],'w'); w=out.write
if len(sys.argv)>3:
    with open(sys.argv[3],'w') as sf:
        for ww,kind in sel: sf.write('%08x\n'%ww)
w('''\t.syntax unified
\t.arm
\t.text
\t.globl run_all
\t.type run_all, %function
run_all:
\tpush\t{r4-r11, lr}
\tmov\tr4, sp
\tmovw\tr5, #0x0008
\tmovt\tr5, #0x083f
\tstr\tr4, [r5]
\tmovw\tr5, #0x0004
\tmovt\tr5, #0x083f
\tstr\tr0, [r5]
\tmovw\tr5, #0x0000
\tmovt\tr5, #0x083f
\tmov\tr0, #0
\tstr\tr0, [r5]
\tb\tdispatch

tramp:
\tpush\t{r0-r12, lr}
\tmrs\tr0, cpsr
\tpush\t{r0}
\tadd\tr3, sp, #60
\tmovw\tr9, #0x000c
\tmovt\tr9, #0x083f
\tstr\tr3, [r9]
\tmovw\tr0, #0x0000
\tmovt\tr0, #0x083f
\tmovw\tr1, #0x0000
\tmovt\tr1, #0x0801
\tldr\tr2, [r0]
\tadd\tr1, r1, r2, lsl #7
\tldr\tr3, [sp]
\tstr\tr3, [r1], #4
\tadd\tr3, sp, #4
\tldmia\tr3!, {r4-r12}
\tstmia\tr1!, {r4-r12}
\tldmia\tr3, {r4-r8}
\tstmia\tr1!, {r4-r8}
\tmovw\tr9, #0x000c
\tmovt\tr9, #0x083f
\tldr\tr3, [r9]
\tstr\tr3, [r1]
\tmovw\tr4, #0x0000
\tmovt\tr4, #0x0800
\tmovw\tr5, #0x2000
\tmovw\tr6, #0x9dc5
\tmovt\tr6, #0x811c
\tmovw\tr7, #0x0193
\tmovt\tr7, #0x0100
9:
\tldr\tr8, [r4], #4
\teor\tr6, r6, r8
\tmul\tr6, r6, r7
\tsubs\tr5, r5, #1
\tbne\t9b
\tstr\tr6, [r1, #4]
\tldr\tr2, [r0]
\tadd\tr2, r2, #1
\tstr\tr2, [r0]
\tb\tdispatch

dispatch:
\tmovw\tr0, #0x0000
\tmovt\tr0, #0x083f
\tldr\tr2, [r0]
\tldr\tr3, [r0, #4]
\tcmp\tr2, r3
\tbge\trun_done
\tmov\tr0, #0
\tcmp\tr0, r0
\tadr\tr1, entries
\tadd\tr1, r1, r2, lsl #7
\tbx\tr1

run_done:
\tmovw\tr5, #0x0008
\tmovt\tr5, #0x083f
\tldr\tsp, [r5]
\tpop\t{r4-r11, pc}

\t.balign 128
entries:
''')
for ww,kind in sel:
    w('\t.balign 128\n')
    w(setup(kind,ww)+'\n')
    w('\t.inst\t0x%08x\t@ %08x\n' % ((ww & 0x0fffffff) | 0xe0000000, ww))
    w('\tb\ttramp\n')
out.close()
