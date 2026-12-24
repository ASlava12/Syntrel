#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

static int write_all(int fd,const char* data,size_t length) {
    while (length) {
        ssize_t written=write(fd,data,length);
        if (written<0 && errno==EINTR) continue;
        if (written<=0) return 0;
        data+=written;
        length-=(size_t)written;
    }
    return 1;
}

static int split(int n) {
    char out[8192],err[8192];
    memset(out,'o',sizeof(out));
    memset(err,'e',sizeof(err));
    for (int i=0;i<n;++i) {
        if (!write_all(STDOUT_FILENO,out,sizeof(out)) || !write_all(STDERR_FILENO,err,sizeof(err))) return 5;
    }
    return 37;
}

int main(int argc,char** argv) {
    if (argc==1) {
        // Fill stderr before accepting input. A synchronous writer deadlocks.
        char buffer[8192];
        memset(buffer,'e',sizeof(buffer));
        for (int i=0;i<32;++i)
            if (!write_all(STDERR_FILENO,buffer,sizeof(buffer))) return 5;
        for (;;) {
            ssize_t n=read(STDIN_FILENO,buffer,sizeof(buffer));
            if (n<0 && errno==EINTR) continue;
            if (n<0) return 6;
            if (!n) return 0;
            if (!write_all(STDOUT_FILENO,buffer,(size_t)n)) return 5;
        }
    }
    if (!strcmp(argv[1],"wide")) {
        if (argc!=10) return 7;
        for (int i=2;i<argc;++i)
            if (strlen(argv[i])!=65536 || strspn(argv[i],"x")!=65536) return 8;
        return 0;
    }
    if (!strcmp(argv[1],"large")) {
        char buffer[8192]={0};
        for (int i=0;i<256;++i)
            if (!write_all(STDOUT_FILENO,buffer,sizeof(buffer))) return 5;
        return 0;
    }
    if (!strcmp(argv[1],"count")) {
        if (fcntl(STDIN_FILENO,F_GETFL)&O_NONBLOCK) return 7;
        char buffer[8192];
        size_t count=0;
        for (;;) {
            ssize_t n=read(STDIN_FILENO,buffer,sizeof(buffer));
            if (n<0 && errno==EINTR) continue;
            if (n<0) return 6;
            if (!n) return count==2097152?0:8;
            count+=(size_t)n;
        }
    }
    if (!strcmp(argv[1],"produce")) {
        char buffer[8192];
        for (size_t i=0;i<sizeof(buffer);++i) buffer[i]=(char)(i%256);
        for (int i=0;i<48;++i)
            if (!write_all(STDOUT_FILENO,buffer,sizeof(buffer))) return 5;
        return 0;
    }
    if (!strcmp(argv[1],"inherited") && argc==3) {
        pid_t child=fork();
        if (child<0) return 3;
        if (child>0) return 0;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        usleep(100000);
        int fd=open(argv[2],O_WRONLY|O_CREAT|O_EXCL,0600);
        if (fd<0) return 3;
        char buffer[8192];
        for (;;) {
            ssize_t n=read(STDIN_FILENO,buffer,sizeof(buffer));
            if (n<0 && errno==EINTR) continue;
            if (n<=0) break;
            if (!write_all(fd,buffer,(size_t)n)) return 5;
        }
        close(fd);
        return 0;
    }
    if (!strcmp(argv[1],"reject")) {
        close(STDIN_FILENO);
        return write_all(STDOUT_FILENO,"done",4)?23:5;
    }
    if (!strcmp(argv[1],"split")) return split(32);
    if (!strcmp(argv[1],"exact")) return split(64);
    if (!strcmp(argv[1],"limit")) {
        if (split(64)!=37) return 5;
        return write_all(STDERR_FILENO,"x",1)?0:5;
    }
    if (!strcmp(argv[1],"closed")) {
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        sleep(3);
        return 0;
    }
    if (!strcmp(argv[1],"raw")) {
        const char out[]={0,'a',(char)0xff,'\n'};
        const char err[]={'b',0,(char)0xfe,'\n'};
        char input;
        if (read(STDIN_FILENO,&input,1)!=0 || fcntl(8,F_GETFD)>=0 || errno!=EBADF) return 3;
        return write_all(STDOUT_FILENO,out,sizeof(out)) && write_all(STDERR_FILENO,err,sizeof(err))?127:5;
    }
    if (!strcmp(argv[1],"signal")) {
        raise(SIGTERM);
        return 3;
    }
    if (!strcmp(argv[1],"argv")) {
        return argc==5 && !strcmp(argv[2],"") && !strcmp(argv[3],"$(literal)") && !strcmp(argv[4],"two words")?0:3;
    }
    if (!strcmp(argv[1],"descendant") && argc==3) {
        pid_t child=fork();
        if (child<0) return 3;
        if (child>0) return 0;
        sleep(2);
        int fd=open(argv[2],O_WRONLY|O_CREAT|O_EXCL,0600);
        if (fd>=0) close(fd);
        return 0;
    }
    return 2;
}
