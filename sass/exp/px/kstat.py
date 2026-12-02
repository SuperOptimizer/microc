# kstat.py A.dis B.dis [KERNEL]: per kernel of two `sasstool dis` outputs (ptxas, ours): instructions, stall sum, and a few mnemonic counts;
# with KERNEL (a substring) the mnemonic histogram of that kernel, largest differences first
import sys,re,collections
def load(f):
    K=collections.OrderedDict(); cur=None
    for l in open(f,errors='replace'):
        if l.startswith('.text.'): cur=l.strip()[6:-1]; K[cur]=[]; continue
        m=re.match(r'\s*/\*([0-9a-f]+)\*/ \[B([-0-9]*):R(.):W(.):(.):S(\d+)[^\]]*\] (.*?)\s*/\*',l)
        if m and cur is not None: K[cur].append((int(m.group(6)),m.group(7),m.group(3)!='-',m.group(4)!='-',m.group(2)))
    return K
def mn(t): return re.sub(r'^@!?U?P\d ','',t).split()[0]
def base(t):
    m=mn(t); b=m.split('.')[0]
    if b=='IADD' and '.64' in m: return 'IADD.64'
    if b=='IMAD' and 'WIDE' in m: return 'IMAD.WIDE'
    if b=='MOV' : return 'MOV' if not re.search(r'0x|RZ',t.split(',')[-1]) else 'MOVimm'
    return b
A=load(sys.argv[1]); B=load(sys.argv[2]); sel=sys.argv[3] if len(sys.argv)>3 else None
def short(k):
    m=re.match(r'_Z\d+([a-z_0-9]+?_k|[a-z_0-9]+?)(ILb(\d)ELi(\d)E)?(E|P|v|$)',k)
    return (m.group(1)+('<%s,%s>'%(m.group(3),m.group(4)) if m.group(2) else '')) if m else k[:20]
if not sel: print('%-14s %11s %13s %5s  %9s %9s %9s %9s %9s %9s'%('kernel','insns p/o','stall p/o','ratio','MOV','IADD.64','LDL','STL','BRA','NOP'))
for k in A:
    if k not in B: continue
    a,b=A[k],B[k]; ha=collections.Counter(base(t[1]) for t in a); hb=collections.Counter(base(t[1]) for t in b)
    sa=sum(t[0] for t in a); sb=sum(t[0] for t in b)
    if sel:
        if sel not in short(k) and sel not in k: continue
        print(short(k),len(a),len(b),'stall',sa,sb)
        sta=collections.Counter(); stb=collections.Counter()
        for t in a: sta[base(t[1])]+=t[0]
        for t in b: stb[base(t[1])]+=t[0]
        for m in sorted(set(ha)|set(hb),key=lambda m:-abs(stb[m]-sta[m]))[:int(sys.argv[4]) if len(sys.argv)>4 else 30]:
            print('  %-12s n %5d %5d   stall %6d %6d  (%+d)'%(m,ha[m],hb[m],sta[m],stb[m],stb[m]-sta[m]))
    else:
        f=lambda m:'%4d/%-4d'%(ha[m],hb[m])
        print('%-14s %5d/%-5d %6d/%-6d %5.2f  %s %s %s %s %s %s'%(short(k),len(a),len(b),sa,sb,sb/max(sa,1),f('MOV'),f('IADD.64'),f('LDL'),f('STL'),f('BRA'),f('NOP')))
