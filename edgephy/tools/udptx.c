/* board -> PC UDP throughput: udptx IP PORT Mbit/s seconds datagram_bytes ; prints CPU use */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static void cpu(long long *b,long long *i){FILE*f=fopen("/proc/stat","r");long long u,n,s,id,io,irq,si;fscanf(f,"cpu %lld %lld %lld %lld %lld %lld %lld",&u,&n,&s,&id,&io,&irq,&si);fclose(f);*b=u+n+s+irq+si;*i=id+io;}
int main(int c,char**v){
  int sd=socket(AF_INET,SOCK_DGRAM,0); struct sockaddr_in a={0}; a.sin_family=AF_INET; a.sin_port=htons(atoi(v[2])); inet_pton(AF_INET,v[1],&a.sin_addr);
  int buf=4<<20; setsockopt(sd,SOL_SOCKET,SO_SNDBUF,&buf,sizeof buf);
  double rate=atof(v[3])*1e6/8, secs=atof(v[4]); int n=atoi(v[5]); char *p=calloc(1,n);
  long long b0,i0,b1,i1; cpu(&b0,&i0); double t0=now(); long long sent=0, err=0;
  while(now()-t0<secs){ while(sent < (now()-t0)*rate){ if(sendto(sd,p,n,0,(void*)&a,sizeof a)<0) err++; else sent+=n; } usleep(200);} 
  cpu(&b1,&i1); printf("envoye %.1f Mbit/s, erreurs %lld, CPU total %.0f %% (2 coeurs = 200 %%)\n",sent*8/secs/1e6,err,200.0*(b1-b0)/((b1-b0)+(i1-i0)));
}
