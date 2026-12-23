#include<reent.h>
#include<stdlib.h>
#include<stdint.h>
#include<unistd.h>
#include<utility>
#include<charconv>
#include<iterator>
#include<fcntl.h>
#include<errno.h>

int _getpid_r(struct _reent *)
{
    return 1;
}

[[gnu::weak]]
void _exit(int status)
{
    __write_terminal("progrom exit: ");
    char buf[16] = {};
    std::to_chars(std::begin(buf), std::end(buf), status, 10);
    __write_terminal(buf);
    __write_terminal("\r\n");
    while(1){}
    std::unreachable();
}

int reboot(int op)
{
    int fd = open("/dev/reboot", O_WRONLY);
    if(fd < 0)
        return -1;

    // 写入后设备应执行重启，正常情况下不会返回。
    int n = write(fd, &op, sizeof op);
    int error = n < 0 ? errno : EIO;
    close(fd);
    errno = error;
    return -1;
}