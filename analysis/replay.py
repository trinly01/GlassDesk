import numpy as np, sys
def mul(a,b):
    w1,x1,y1,z1=a; w2,x2,y2,z2=b
    return np.array([w1*w2-x1*x2-y1*y2-z1*z2,w1*x2+x1*w2+y1*z2-z1*y2,w1*y2-x1*z2+y1*w2+z1*x2,w1*z2+x1*y2-y1*x2+z1*w2])
def grav(q):
    w,x,y,z=q; return np.array([2*(x*z-w*y),2*(y*z+w*x),2*(w*w-.5+z*z)])
def ang(a,b): return np.degrees(np.arccos(np.clip(a@b/np.linalg.norm(a)/np.linalg.norm(b),-1,1)))
def load(f):
    out=[]
    for l in open(f):
        try: v=[float(x) for x in l.split(',')]
        except ValueError: continue
        if len(v)==11: out.append(v)
    return np.array(out)
def init(a):
    a=a/np.linalg.norm(a); q=np.array([1+a[2],a[1],-a[0],0.]); return q/np.linalg.norm(q)
def run(d,sign,gain,seed):
    q=init(d[0,8:11]) if seed else np.array([1.,0,0,0]); res=[]
    for i in range(1,len(d)):
        dt=(d[i,0]-d[i-1,0])/1000; n=max(1,int(round(dt/.001)))
        g=(d[i,5:8]+d[i-1,5:8])/2; a=d[i,8:11]/np.linalg.norm(d[i,8:11])
        for _ in range(n):
            w=g+sign*gain*np.cross(a,grav(q))
            q=q+.5*dt/n*mul(q,np.r_[0,w]); q/=np.linalg.norm(q)
        res.append(ang(grav(q),a))
    return np.array(res)
if __name__=='__main__':
    for f in ['imudump.csv','imudump2.csv','imudump_cued.csv']:
        d=load(f); t=d[:,0]/1000
        g=np.degrees(np.linalg.norm(d[:,5:8],axis=1)); still=g<1.5
        e=np.array([ang(grav(r[1:5]),r[8:11]) for r in d])
        print(f,'rows',len(d),'gyro max deg/s %.0f'%g.max())
        print('  shipped filter, predicted-vs-measured up (deg; 180=upside down):')
        for T in np.linspace(3,t[-1]-1,8):
            m=(abs(t-T)<1)&still
            if m.any(): print('   t=%5.1f err=%.1f'%(T,np.median(e[m])),end='')
        print()
        for name,s,k,seed in [('correct sign, identity start',1,.5,False),('correct sign, gravity seeded',1,.5,True),('gyro only, seeded',0,0,True)]:
            r=run(d,s,k,seed); st=still[1:]
            print('  %-32s'%name,' '.join('%.1f:%.2f'%(T,r[np.argmin(abs(t[1:]-T))]) for T in (1,3,8,15,30,44)),'| still median %.2f'%np.median(r[st&(t[1:]>15)]))
