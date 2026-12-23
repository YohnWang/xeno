#pragma once

#include<memory>

#include<lfs.h>

#include<xeno/filesystem/vfs.h>

namespace xeno
{

struct littlefs_state;

// 一个对象对应一个 littlefs 卷。
class littlefs final: public ifs
{
    std::unique_ptr<littlefs_state> state_;

public:
    explicit littlefs(const lfs_config &config);
    ~littlefs();

    int format();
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
