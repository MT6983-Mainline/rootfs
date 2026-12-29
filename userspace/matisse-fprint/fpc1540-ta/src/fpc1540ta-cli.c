#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

int main(int argc,char**argv){
    const char *sock=getenv("FPC1540TA_SOCK"); if(!sock) sock="/run/fpc1540ta.sock";
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    if(fd<0){perror("socket");return 2;}
    struct sockaddr_un sa; memset(&sa,0,sizeof sa); sa.sun_family=AF_UNIX;
    strncpy(sa.sun_path,sock,sizeof(sa.sun_path)-1);
    if(connect(fd,(struct sockaddr*)&sa,sizeof sa)){ perror("connect"); return 2; }
    char line[1024]={0};
    for(int i=1;i<argc;i++){ strncat(line,argv[i],sizeof(line)-strlen(line)-2); if(i<argc-1) strncat(line," ",sizeof(line)-strlen(line)-1); }
    strncat(line,"\n",sizeof(line)-strlen(line)-1);
    if(write(fd,line,strlen(line))<0){ perror("write"); return 2; }
    char buf[8192]; ssize_t n; int got=0;
    while((n=read(fd,buf,sizeof buf-1))>0){
        buf[n]=0; fputs(buf,stdout);
        if(strchr(buf,'\n')){ got=1; break; }
    }
    close(fd);
    return got?0:1;
}
