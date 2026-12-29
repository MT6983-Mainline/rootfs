#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
struct xf { uint32_t tx_len; uint32_t rx_len; uint64_t tx; uint64_t rx; };
#define RAW _IOWR(0xfc, 0x0a, struct xf)
#define PWR _IOW(0xfc, 0x01, uint32_t)
static void t(int fd,const char*name,const unsigned char*tx,int tl,int rl){
    unsigned char rx[16]={0}; struct xf x={(uint32_t)tl,(uint32_t)rl,(uint64_t)(uintptr_t)tx,(uint64_t)(uintptr_t)rx};
    int r=ioctl(fd,RAW,&x);
    printf("%-20s r=%d rx=",name,r);
    for(int i=0;i<rl && i<16;i++) printf("%02x ",rx[i]);
    printf("\n");
}
int main(void){
    int fd=open("/dev/fpc1540",O_RDWR); if(fd<0){perror("open");return 1;}
    uint32_t p=1; ioctl(fd,PWR,&p);
    unsigned char w[]={0x54,0x00,0x58,0x00,0x70};
    struct xf xw={5,0,(uint64_t)(uintptr_t)w,0};
    printf("write 0x54 -> %d\n",ioctl(fd,RAW,&xw));
    usleep(2000);
    unsigned char a[]={0x54}; unsigned char b[]={0x54,0x00};
    t(fd,"54 rx6",a,1,6); t(fd,"54 rx8",a,1,8);
    t(fd,"54,0 rx6",b,2,6); t(fd,"54,0 rx8",b,2,8); t(fd,"54,0 rx10",b,2,10);
    close(fd); return 0;
}
