#pragma once

#include<memory>

#include<xeno/filesystem/vfs.h>

namespace xeno
{

struct fatfs_state;

// 一个对象对应一个已挂载的 FAT 卷。构造不访问存储，先用 mount 挂载，
// 再交给 vfs 挂到某个目录下。
class fatfs final: public ifs
{
    std::unique_ptr<fatfs_state> state_;

public:
    explicit fatfs(unsigned volume);
    ~fatfs();

    int mount();
    int umount();

    const char *fs_type() const override;
    int statfs(struct statfs *buf) override;

    int open(const char *pathname, int flags) override;
    int close(int fd) override;

    int mkdir(const char *pathname, mode_t mode) override;
    int rmdir(const char *pathname) override;
    int unlink(const char *pathname) override;
    int rename(const char *oldpath, const char *newpath) override;
    int stat(const char *pathname, struct stat *buf) override;
};

}
