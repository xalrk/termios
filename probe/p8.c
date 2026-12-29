#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#define P(...) do{printf(__VA_ARGS__);fflush(stdout);}while(0)
static int R(long r){return r<0?-errno:(int)r;}
static int pl(int fd,int e){struct pollfd p={fd,e,0};int r=poll(&p,1,0);return r<0?-errno:p.revents;}
static void st(const char*w,int fd){int n=-1;ioctl(fd,FIONREAD,&n);P("  %s: in %x out %x both %x fionread %d\n",w,pl(fd,POLLIN),pl(fd,POLLOUT),pl(fd,POLLIN|POLLOUT),n);}
static struct sockaddr_in lo(void){struct sockaddr_in a={0};a.sin_family=AF_INET;a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);return a;}
int main(void){P("OUT-BEGIN\n");alarm(30);signal(SIGPIPE,SIG_IGN);char b[64];
 for(int tcp=0;tcp<2;tcp++)for(int how=0;how<4;how++){int p[2];if(tcp){struct sockaddr_in a=lo();socklen_t n=sizeof a;int l=socket(AF_INET,SOCK_STREAM,0);bind(l,(void*)&a,n);listen(l,5);getsockname(l,(void*)&a,&n);p[0]=socket(AF_INET,SOCK_STREAM,0);connect(p[0],(void*)&a,n);p[1]=accept(l,0,0);close(l);}else socketpair(AF_UNIX,SOCK_STREAM,0,p);
  static const char*const N[]={"peer shut WR with data","we shut WR","peer closed","peer closed with bytes unread"};P("%s, %s\n",tcp?"tcp":"unix",N[how]);
  if(how==0){write(p[1],"abc",3);shutdown(p[1],SHUT_WR);}else if(how==1)shutdown(p[0],SHUT_WR);else{if(how==3)write(p[0],"x",1);usleep(20000);close(p[1]);}
  usleep(50000);st("now",p[0]);int r=R(recv(p[0],b,64,MSG_DONTWAIT));if(how!=1)P("  read %d then %d\n",how==1?0:r,R(recv(p[0],b,64,MSG_DONTWAIT)));st("after",p[0]);if(how>1)P("  write %d\n",R(write(p[0],"x",1)));if(how==1)P("  read -\n");}
 for(int v=0;v<3;v++){struct sockaddr_in a=lo();socklen_t n=sizeof a;int s=socket(AF_INET,SOCK_DGRAM,0);bind(s,(void*)&a,n);getsockname(s,(void*)&a,&n);int u=socket(AF_INET,SOCK_DGRAM,0);fcntl(u,F_SETFL,O_NONBLOCK);connect(u,(void*)&a,n);if(v==2){send(u,"q",1,0);n=sizeof a;recvfrom(s,b,64,0,(void*)&a,&n);sendto(s,"answer",6,0,(void*)&a,n);usleep(20000);recv(u,b,64,0);}close(s);P("udp refused %d: send %d",v,R(send(u,"x",1,0)));if(v!=1)usleep(50000);P("\n");st("now",u);P("  recv %d",R(recv(u,b,64,0)));P(" again %d",R(recv(u,b,64,0)));int e=0;n=4;getsockopt(u,SOL_SOCKET,SO_ERROR,&e,&n);P(" SO_ERROR %d send %d\n",e,R(send(u,"x",1,0)));}
 char d[]="/tmp/p8XXXXXX";mkdtemp(d);chdir(d);mkdir("g",0755);int g=open("g",O_RDONLY);rmdir("g");struct stat t;fstat(g,&t);P("removed dir nlink %d, fstatat . %d .. %d\n",(int)t.st_nlink,R(fstatat(g,".",&t,0)),R(fstatat(g,"..",&t,0)));
 int f=open("f",O_CREAT|O_RDWR,0644);link("f","h");char w[4096]="";
#ifdef F_GETPATH
 unlink("f");P("one of two names gone %d %s",R(fcntl(f,F_GETPATH,w)),w);unlink("h");w[0]=0;P(", both %d %s\n",R(fcntl(f,F_GETPATH,w)),w);
 f=open("k",O_CREAT|O_RDWR,0644);unlink("k");w[0]=0;P("the only name gone %d %s",R(fcntl(f,F_GETPATH,w)),w);f=open("m",O_CREAT|O_RDWR,0644);close(open("n",O_CREAT|O_RDWR,0644));rename("n","m");w[0]=0;P(", replaced %d %s\n",R(fcntl(f,F_GETPATH,w)),w);
#endif
 P("OUT-END\n");_exit(0);}
