/* cost of the sdr-cmts upstream kernels per burst (64-QAM, 2000 data symbols, 2.716 sps) */
#include "usdsp.c"
#include <stdio.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static float frand(void){return (float)rand()/RAND_MAX-0.5f;}
int main(void){
  double sps=41.712e6/3/5.12e6; int NS=2000, NPRE=64, NT=45, EQ=11;
  int nx=(int)((NS+NPRE+40)*sps); float *x=malloc(8*nx), *y=malloc(8*(nx+NT)), h[64];
  for(int i=0;i<2*nx;i++) x[i]=frand(); for(int i=0;i<NT;i++) h[i]=frand();
  float pre[2*NPRE]; int offs[NPRE], uoffs[NPRE]; for(int k=0;k<NPRE;k++){pre[2*k]=(k&1)?.7f:-.7f;pre[2*k+1]=(k&2)?.7f:-.7f;offs[k]=lround(k*sps);uoffs[k]=lround(k*sps*8);}
  int npos=64; float *wk=malloc(4*11*4096), *m=wk+5*4096,*rho=wk+6*4096,*c1=wk+7*4096,*c2=wk+9*4096;
  int nyu=(int)((NPRE*sps+40)*8); float *yu=malloc(8*nyu);
  float *r=malloc(8*NS),*tmp=malloc(8*NS),*o=malloc(8*NS); int *idx=malloc(4*NS);
  float w[2*16]; for(int i=0;i<2*EQ;i++) w[i]=i==EQ-1?1:0.01f*frand();
  float pts[128]; int lut[64]; for(int i=0;i<8;i++)for(int j=0;j<8;j++){pts[2*(i*8+j)]=-7+2*i;pts[2*(i*8+j)+1]=-7+2*j;lut[i*8+j]=i*8+j;}
  for(int i=0;i<2*NS;i++) r[i]=frand()*16;
  uint8_t raw[NS], msg[NS], prbs[1<<16]; for(int i=0;i<(1<<16);i++)prbs[i]=rand(); int fx;
  int layout[12]; for(int i=0;i<12;i++)layout[i]=100+ (i<11?0:0);

  double T[8]={0}; int R=300;
  for(int it=0;it<R;it++){
    double t0=now(); fir_cr(x,nx,h,NT,y);
    double t1=now(); pre_metric(y,10,npos,offs,pre,NPRE,wk,m,rho,c1,c2);
    interp_symbols(y,nx,10.0,1.0/8,nyu,yu); pre_metric(yu,10,33,uoffs,pre,NPRE,wk,m,rho,c1,c2);
    double t2=now(); interp_symbols(y,nx,40.0,sps,NS,r);
    double t3=now(); eq_track(r,NS,w,EQ,pts,64,8,-7,2,lut,0.08f,0.004f,tmp,o,idx);
    double t4=now(); int nb=symbols_to_bytes(idx,NS,6,prbs,1<<16,raw);
    double t5=now(); rs_decode_many(raw,nb,layout,12,16,0,msg,&fx);
    double t6=now();
    T[0]+=t1-t0;T[1]+=t2-t1;T[2]+=t3-t2;T[3]+=t4-t3;T[4]+=t5-t4;T[5]+=t6-t5;
  }
  const char*n[]={"filtre adapte","recherche preambule","interp symboles","egaliseur+suivi","octets","RS (12 mots, 16 sym parite, erreurs)"};
  double tot=0; for(int i=0;i<6;i++){printf("%-38s %8.1f us\n",n[i],T[i]/R*1e6);tot+=T[i];}
  printf("%-38s %8.1f us pour %d symboles = %.1f ns/symbole -> %.0f %% d'un coeur a 10,24 Msym/s\n","total",tot/R*1e6,NS,tot/R/NS*1e9,tot/R/NS*10.24e6*100);
  return 0;}
