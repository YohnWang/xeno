#include"xeno/fatfs.h"

#include"xeno/filesystem/dirfile.h"
#include"xeno/filesystem/path.h"

#include<stdint.h>

// FatFs 的 DIR 和 POSIX 的 DIR 同名，放进独立命名空间再引入名称
namespace ff
{
#include"ff.h"
}

#include<algorithm>
#include<array>
#include<climits>
#include<cstdint>
#include<flat_map>
#include<limits>
#include<mutex>
#include<string>
#include<string_view>

namespace xeno
{

using namespace ff;

struct fatfs_state
{
    FATFS volume{};
    unsigned index = 0;
    bool mounted = false;
    unsigned generation = 0;
    // 普通文件的打开计数，键是 VFS 内的规范路径
    std::flat_map<std::string, unsigned, std::less<>> open_counts;

    std::string volume_name() const
    {
        std::string s;
        s.push_back((char)('0' + index));
        s.push_back(':');
        return s;
    }

    std::string full_path(std::string_view relative) const
    {
        std::string s = volume_name();
        s.append(relative);
        return s;
    }

    bool has_open(std::string_view p) const
    {
        return open_counts.contains(p);
    }

    // p 本身或其子树内有打开的文件
    bool has_open_under(std::string_view p) const
    {
        for(auto &&[key, count]: open_counts)
        {
            if(key == p)
                return true;
            if(key.size() > p.size() && key.starts_with(p))
            {
                if(p == "/" || key[p.size()] == '/')
                    return true;
            }
        }
        return false;
    }
};

namespace
{

std::mutex& fatfs_mutex()
{
    static std::mutex m;
    return m;
}

constinit bool volume_used[FF_VOLUMES] = {};

static_assert(sizeof(TCHAR) == 1, "fatfs adapter requires a byte-sized TCHAR");

int error_for(FRESULT fr)
{
    switch(fr)
    {
    case FR_OK: return 0;
    case FR_NO_FILE:
    case FR_NO_PATH: return ENOENT;
    case FR_INVALID_NAME: return EINVAL;
    case FR_DENIED: return EACCES;
    case FR_EXIST: return EEXIST;
    case FR_INVALID_OBJECT: return EBADF;
    case FR_WRITE_PROTECTED: return EROFS;
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
    case FR_NOT_READY: return ENODEV;
    case FR_TIMEOUT: return ETIMEDOUT;
    case FR_LOCKED: return EBUSY;
    case FR_NOT_ENOUGH_CORE: return ENOMEM;
    case FR_TOO_MANY_OPEN_FILES: return EMFILE;
    case FR_INVALID_PARAMETER: return EINVAL;
    default: return EIO;
    }
}

int fail(FRESULT fr)
{
    errno = error_for(fr);
    return -1;
}

constexpr uint64_t max_file_size()
{
    uint64_t a = (uint64_t)std::numeric_limits<FSIZE_t>::max();
    uint64_t b = (uint64_t)std::numeric_limits<off_t>::max();
    return a < b ? a : b;
}

mode_t entry_mode(bool dir, BYTE attrib)
{
    mode_t perm = dir ? 0755 : 0644;
    if(attrib & AM_RDO)
        perm &= ~0222;
    return (dir ? S_IFDIR : S_IFREG) | perm;
}

void make_stat(struct stat *buf, mode_t mode, uint64_t size)
{
    *buf = {};
    buf->st_mode = mode;
    buf->st_nlink = S_ISDIR(mode) ? 2 : 1;
    buf->st_size = S_ISDIR(mode) ? 0 : (off_t)size;
    buf->st_blksize = FF_MAX_SS;
    buf->st_blocks = (off_t)((size + FF_MAX_SS - 1) / FF_MAX_SS);
}

class fatfile final: public ifile
{
    friend class xeno::fatfs;

    fatfs_state *state_;
    FIL fil_{};
    std::string key_;
    std::string path_;
    int flags_;
    int fd_ = -1;
    off_t pos_ = 0;
    unsigned generation_;

    fatfile(fatfs *fs, fatfs_state *state, std::string key,
            std::string path, int flags):
        ifile{fs}, state_{state}, key_{std::move(key)},
        path_{std::move(path)}, flags_{flags},
        generation_{state->generation} {}

    bool live_locked() const
    {
        return state_->mounted && generation_ == state_->generation;
    }

public:
    int open(const char *, int) override
    {
        fd_ = fd_alloc();
        return fd_;
    }

    int close() override;

    int read(void *buf, size_t size) override;
    int write(const void *buf, size_t size) override;
    off_t lseek(off_t offset, int whence) override;
    int truncate(const char *, off_t length) override;
    int sync() override;
    int fstat(struct stat *buf) override;
};

class fatdir final: public dirfile
{
public:
    fatdir(xeno::ifs *fs, mode_t mode): dirfile{fs, mode, 0} {}
};

int open_directory_locked(fatfs *fs, const fatfs_state *state,
                          const std::string &key, mode_t mode, int flags)
{
    std::string full = state->full_path(key);
    ff::DIR dir{};
    FRESULT fr = f_opendir(&dir, full.c_str());
    if(fr != FR_OK)
        return fail(fr);

    auto *d = new fatdir{fs, mode};
    d->add_entry(".", mode, 0);
    d->add_entry("..", S_IFDIR | 0555, 0);

    FILINFO fi{};
    for(;;)
    {
        fr = f_readdir(&dir, &fi);
        if(fr != FR_OK)
        {
            f_closedir(&dir);
            delete d;
            return fail(fr);
        }
        if(fi.fname[0] == '\0')
            break;
        bool is_dir = (fi.fattrib & AM_DIR) != 0;
        d->add_entry(fi.fname, entry_mode(is_dir, fi.fattrib), 0);
    }

    fr = f_closedir(&dir);
    if(fr != FR_OK)
    {
        delete d;
        return fail(fr);
    }

    int fd = d->open("", flags);
    if(fd < 0)
        delete d;
    return fd;
}

// 返回 1 表示空，0 表示非空，-1 表示失败
int dir_empty_locked(const std::string &full)
{
    ff::DIR dir{};
    FRESULT fr = f_opendir(&dir, full.c_str());
    if(fr != FR_OK)
    {
        fail(fr);
        return -1;
    }

    bool empty = true;
    FILINFO fi{};
    for(;;)
    {
        fr = f_readdir(&dir, &fi);
        if(fr != FR_OK)
            break;
        if(fi.fname[0] == '\0')
            break;
        empty = false;
        break;
    }

    if(fr == FR_OK)
        fr = f_closedir(&dir);
    if(fr != FR_OK)
    {
        fail(fr);
        return -1;
    }
    return empty ? 1 : 0;
}

void add_open_locked(fatfs_state *state, const std::string &key)
{
    state->open_counts[key]++;
}

void remove_open_locked(fatfs_state *state, const std::string &key)
{
    auto it = state->open_counts.find(key);
    if(it == state->open_counts.end())
        return;
    if(--it->second == 0)
        state->open_counts.erase(it);
}

int fatfile::close()
{
    int f = -1;
    int e = 0;
    {
        std::lock_guard _{fatfs_mutex()};
        if(fd_ == -1)
            return 0;
        f = fd_;
        fd_ = -1;
        if(live_locked())
        {
            FRESULT fr = f_close(&fil_);
            if(fr != FR_OK)
                e = error_for(fr);
            remove_open_locked(state_, key_);
        }
    }

    if(fd_dealloc(f) < 0 && e == 0)
        return -1;
    if(e != 0)
    {
        errno = e;
        return -1;
    }
    return 0;
}

int fatfile::read(void *buf, size_t size)
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags_ & O_ACCMODE) == O_WRONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(size == 0)
        return 0;

    size_t limit = std::min(size, (size_t)INT_MAX);
    FRESULT fr = f_lseek(&fil_, (FSIZE_t)pos_);
    if(fr != FR_OK)
        return fail(fr);

    size_t total = 0;
    while(total < limit)
    {
        UINT chunk = (UINT)std::min<size_t>(limit - total,
                                            std::numeric_limits<UINT>::max());
        UINT br = 0;
        fr = f_read(&fil_, static_cast<char*>(buf) + total, chunk, &br);
        total += br;
        if(fr != FR_OK || br < chunk)
            break;
    }

    pos_ += (off_t)total;
    if(fr != FR_OK)
    {
        if(total > 0)
            return (int)total;
        return fail(fr);
    }
    return (int)total;
}

int fatfile::write(const void *buf, size_t size)
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags_ & O_ACCMODE) == O_RDONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(size == 0)
        return 0;

    constexpr uint64_t max_size = max_file_size();
    if(flags_ & O_APPEND)
        pos_ = (off_t)f_size(&fil_);
    if((uint64_t)pos_ > max_size)
    {
        errno = EOVERFLOW;
        return -1;
    }

    uint64_t room = max_size - (uint64_t)pos_;
    if(room == 0)
    {
        errno = EOVERFLOW;
        return -1;
    }

    size_t limit = (size_t)std::min<uint64_t>(
        std::min<size_t>(size, (size_t)INT_MAX), room);
    FRESULT fr = f_lseek(&fil_, (FSIZE_t)pos_);
    if(fr != FR_OK)
        return fail(fr);

    size_t total = 0;
    while(total < limit)
    {
        UINT chunk = (UINT)std::min<size_t>(limit - total,
                                            std::numeric_limits<UINT>::max());
        UINT bw = 0;
        fr = f_write(&fil_, static_cast<const char*>(buf) + total, chunk, &bw);
        total += bw;
        if(fr != FR_OK || bw < chunk)
            break;
    }

    pos_ += (off_t)total;
    if(fr != FR_OK)
    {
        if(total > 0)
            return (int)total;
        return fail(fr);
    }
    return (int)total;
}

off_t fatfile::lseek(off_t offset, int whence)
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    uint64_t base;
    switch(whence)
    {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (uint64_t)pos_; break;
    case SEEK_END: base = (uint64_t)f_size(&fil_); break;
    default:
        errno = EINVAL;
        return -1;
    }

    constexpr uint64_t max_size = max_file_size();
    uint64_t n;
    if(offset < 0)
    {
        uint64_t mag = (uint64_t)(-(offset + 1)) + 1;
        if(mag > base)
        {
            errno = EINVAL;
            return -1;
        }
        n = base - mag;
    }
    else
    {
        uint64_t add = (uint64_t)offset;
        if(base > max_size || add > max_size - base)
        {
            errno = EOVERFLOW;
            return -1;
        }
        n = base + add;
    }

    if(n > max_size)
    {
        errno = EOVERFLOW;
        return -1;
    }

    pos_ = (off_t)n;
    return pos_;
}

int fatfile::truncate(const char *, off_t length)
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags_ & O_ACCMODE) == O_RDONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(length < 0)
    {
        errno = EINVAL;
        return -1;
    }
    if((uint64_t)length > max_file_size())
    {
        errno = EINVAL;
        return -1;
    }

    uint64_t old_size = (uint64_t)f_size(&fil_);
    uint64_t new_size = (uint64_t)length;
    if(new_size == old_size)
        return 0;

    if(new_size < old_size)
    {
        FRESULT fr = f_lseek(&fil_, (FSIZE_t)new_size);
        if(fr != FR_OK)
            return fail(fr);
        fr = f_truncate(&fil_);
        if(fr != FR_OK)
            return fail(fr);
        return 0;
    }

    // f_lseek 越过末尾不会扩展文件，用零写穿过去
    std::array<char, 256> zeros{};
    FRESULT fr = f_lseek(&fil_, (FSIZE_t)old_size);
    if(fr != FR_OK)
        return fail(fr);

    uint64_t off = old_size;
    while(off < new_size)
    {
        UINT chunk = (UINT)std::min<uint64_t>(
            zeros.size(), new_size - off);
        UINT bw = 0;
        fr = f_write(&fil_, zeros.data(), chunk, &bw);
        if(fr != FR_OK)
            return fail(fr);
        if(bw == 0)
        {
            errno = EIO;
            return -1;
        }
        off += bw;
    }
    return 0;
}

int fatfile::sync()
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    FRESULT fr = f_sync(&fil_);
    return fr == FR_OK ? 0 : fail(fr);
}

int fatfile::fstat(struct stat *buf)
{
    std::lock_guard _{fatfs_mutex()};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    FILINFO fi{};
    FRESULT fr = f_stat(path_.c_str(), &fi);
    if(fr != FR_OK)
        return fail(fr);
    // 目录项里的长度要等 f_sync/f_close 才更新，打开的文件以 FIL 为准
    make_stat(buf, entry_mode(false, fi.fattrib), f_size(&fil_));
    return 0;
}

}

fatfs::fatfs(unsigned volume):
    state_{std::make_unique<fatfs_state>()}
{
    state_->index = volume;
}

fatfs::~fatfs()
{
    umount();
}

int fatfs::mount()
{
    std::lock_guard _{fatfs_mutex()};
    if(state_->mounted)
        return 0;
    if(state_->index >= FF_VOLUMES || state_->index > 9)
    {
        errno = ENODEV;
        return -1;
    }
    if(volume_used[state_->index])
    {
        errno = EBUSY;
        return -1;
    }

    std::string name = state_->volume_name();
    FRESULT fr = f_mount(&state_->volume, name.c_str(), 1);
    if(fr != FR_OK)
    {
        f_mount(nullptr, name.c_str(), 0);
        errno = error_for(fr);
        return -1;
    }

    volume_used[state_->index] = true;
    state_->mounted = true;
    return 0;
}

int fatfs::umount()
{
    std::lock_guard _{fatfs_mutex()};
    if(!state_->mounted)
        return 0;

    // 先让旧句柄失效，避免重新挂载后还访问到旧卷上的 FIL
    state_->generation++;
    state_->open_counts.clear();
    std::string name = state_->volume_name();
    f_mount(nullptr, name.c_str(), 0);
    volume_used[state_->index] = false;
    state_->mounted = false;
    return 0;
}

int fatfs::open(const char *pathname, int flags)
{
    std::lock_guard _{fatfs_mutex()};
    path p{pathname};
    std::string key = static_cast<std::string>(p);
    std::string full = state_->full_path(key);

    int acc = flags & O_ACCMODE;
    if(acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR)
    {
        errno = EINVAL;
        return -1;
    }
    bool writable = acc != O_RDONLY;

    FILINFO fi{};
    bool exists = true;
    bool is_dir = p.is_root();
    if(!p.is_root())
    {
        FRESULT fr = f_stat(full.c_str(), &fi);
        if(fr == FR_NO_FILE || fr == FR_NO_PATH)
            exists = false;
        else if(fr != FR_OK)
            return fail(fr);
        else
            is_dir = (fi.fattrib & AM_DIR) != 0;
    }

    if(exists)
    {
        if((flags & O_CREAT) && (flags & O_EXCL))
        {
            errno = EEXIST;
            return -1;
        }
        if(is_dir)
        {
            if(acc != O_RDONLY || (flags & O_TRUNC))
            {
                errno = EISDIR;
                return -1;
            }
            mode_t mode = p.is_root() ? (S_IFDIR | 0755) : entry_mode(true, fi.fattrib);
            return open_directory_locked(this, state_.get(), key, mode, flags);
        }
        if(flags & O_DIRECTORY)
        {
            errno = ENOTDIR;
            return -1;
        }
        if((flags & O_TRUNC) && !writable)
        {
            errno = EACCES;
            return -1;
        }
    }
    else
    {
        if(!(flags & O_CREAT))
        {
            errno = ENOENT;
            return -1;
        }
        if(flags & O_DIRECTORY)
        {
            errno = EINVAL;
            return -1;
        }
        if((flags & O_TRUNC) && !writable)
        {
            errno = EACCES;
            return -1;
        }
    }

    BYTE mode = 0;
    if(acc == O_RDONLY)
        mode |= FA_READ;
    else if(acc == O_WRONLY)
        mode |= FA_WRITE;
    else
        mode |= FA_READ | FA_WRITE;

    if(exists)
    {
        mode |= (flags & O_TRUNC) ? FA_CREATE_ALWAYS : FA_OPEN_EXISTING;
    }
    else
    {
        if(!writable)
            mode |= FA_WRITE;
        if(flags & O_TRUNC)
            mode |= FA_CREATE_ALWAYS;
        else if(flags & O_EXCL)
            mode |= FA_CREATE_NEW;
        else
            mode |= FA_OPEN_ALWAYS;
    }

    auto *f = new fatfile{this, state_.get(), key, full, flags};
    FRESULT fr = f_open(&f->fil_, full.c_str(), mode);
    if(fr != FR_OK)
    {
        delete f;
        return fail(fr);
    }

    int fd = f->open("", flags);
    if(fd < 0)
    {
        f_close(&f->fil_);
        delete f;
        return -1;
    }

    add_open_locked(state_.get(), key);
    return fd;
}

int fatfs::close(int fd)
{
    ifile *f = vfs().fget(fd);
    if(f == nullptr)
    {
        errno = EBADF;
        return -1;
    }

    int r = f->close();
    delete f;
    return r;
}

int fatfs::mkdir(const char *pathname, mode_t)
{
    std::lock_guard _{fatfs_mutex()};
    path p{pathname};
    if(p.is_root())
    {
        errno = EEXIST;
        return -1;
    }
    std::string key = static_cast<std::string>(p);
    std::string full = state_->full_path(key);
    FRESULT fr = f_mkdir(full.c_str());
    return fr == FR_OK ? 0 : fail(fr);
}

int fatfs::rmdir(const char *pathname)
{
    std::lock_guard _{fatfs_mutex()};
    path p{pathname};
    if(p.is_root())
    {
        errno = EBUSY;
        return -1;
    }

    std::string key = static_cast<std::string>(p);
    std::string full = state_->full_path(key);
    FILINFO fi{};
    FRESULT fr = f_stat(full.c_str(), &fi);
    if(fr != FR_OK)
        return fail(fr);
    if(!(fi.fattrib & AM_DIR))
    {
        errno = ENOTDIR;
        return -1;
    }

    int empty = dir_empty_locked(full);
    if(empty < 0)
        return -1;
    if(empty == 0)
    {
        errno = ENOTEMPTY;
        return -1;
    }

    fr = f_unlink(full.c_str());
    return fr == FR_OK ? 0 : fail(fr);
}

int fatfs::unlink(const char *pathname)
{
    std::lock_guard _{fatfs_mutex()};
    path p{pathname};
    if(p.is_root())
    {
        errno = EISDIR;
        return -1;
    }

    std::string key = static_cast<std::string>(p);
    std::string full = state_->full_path(key);
    FILINFO fi{};
    FRESULT fr = f_stat(full.c_str(), &fi);
    if(fr != FR_OK)
        return fail(fr);
    if(fi.fattrib & AM_DIR)
    {
        errno = EISDIR;
        return -1;
    }
    if(state_->has_open(key))
    {
        errno = EBUSY;
        return -1;
    }

    fr = f_unlink(full.c_str());
    return fr == FR_OK ? 0 : fail(fr);
}

int fatfs::rename(const char *oldpath, const char *newpath)
{
    std::lock_guard _{fatfs_mutex()};
    path op{oldpath};
    path np{newpath};

    if(op.is_root() || np.is_root())
    {
        errno = EBUSY;
        return -1;
    }

    std::string old_key = static_cast<std::string>(op);
    std::string new_key = static_cast<std::string>(np);
    std::string old_full = state_->full_path(old_key);
    std::string new_full = state_->full_path(new_key);

    FILINFO src{};
    FRESULT fr = f_stat(old_full.c_str(), &src);
    if(fr != FR_OK)
        return fail(fr);

    if(old_key == new_key)
        return 0;

    bool src_dir = (src.fattrib & AM_DIR) != 0;
    if(state_->has_open_under(old_key))
    {
        errno = EBUSY;
        return -1;
    }

    if(src_dir && new_key.size() > old_key.size() &&
       new_key.starts_with(old_key) && new_key[old_key.size()] == '/')
    {
        errno = EINVAL;
        return -1;
    }

    FILINFO dst{};
    bool dst_exists = true;
    fr = f_stat(new_full.c_str(), &dst);
    if(fr == FR_NO_FILE || fr == FR_NO_PATH)
        dst_exists = false;
    else if(fr != FR_OK)
        return fail(fr);

    if(dst_exists)
    {
        bool dst_dir = (dst.fattrib & AM_DIR) != 0;
        if(src_dir != dst_dir)
        {
            errno = src_dir ? ENOTDIR : EISDIR;
            return -1;
        }
        if(state_->has_open_under(new_key))
        {
            errno = EBUSY;
            return -1;
        }
        if(dst_dir)
        {
            int empty = dir_empty_locked(new_full);
            if(empty < 0)
                return -1;
            if(empty == 0)
            {
                errno = ENOTEMPTY;
                return -1;
            }
        }

        // f_rename 不覆盖目标；先删目标。删除后改名若失败，目标无法恢复。
        fr = f_unlink(new_full.c_str());
        if(fr != FR_OK)
            return fail(fr);
    }

    fr = f_rename(old_full.c_str(), new_full.c_str());
    return fr == FR_OK ? 0 : fail(fr);
}

int fatfs::stat(const char *pathname, struct stat *buf)
{
    std::lock_guard _{fatfs_mutex()};
    path p{pathname};
    if(p.is_root())
    {
        make_stat(buf, S_IFDIR | 0755, 0);
        return 0;
    }

    std::string key = static_cast<std::string>(p);
    std::string full = state_->full_path(key);
    FILINFO fi{};
    FRESULT fr = f_stat(full.c_str(), &fi);
    if(fr != FR_OK)
        return fail(fr);
    bool is_dir = (fi.fattrib & AM_DIR) != 0;
    make_stat(buf, entry_mode(is_dir, fi.fattrib), fi.fsize);
    return 0;
}

const char *fatfs::fs_type() const
{
    return "fatfs";
}

int fatfs::statfs(struct statfs *buf)
{
    std::lock_guard _{fatfs_mutex()};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    std::string root = state_->full_path("/");
    DWORD free_clusters = 0;
    FATFS *volume = nullptr;
    FRESULT fr = f_getfree(root.c_str(), &free_clusters, &volume);
    if(fr != FR_OK)
        return fail(fr);

#if FF_MAX_SS != FF_MIN_SS
    uint64_t sector_size = volume->ssize;
#else
    uint64_t sector_size = FF_MAX_SS;
#endif
    uint64_t blocks = volume->n_fatent > 2 ? volume->n_fatent - 2 : 0;

    *buf = {};
    buf->f_bsize = (uint64_t)volume->csize * sector_size;
    buf->f_blocks = blocks;
    buf->f_bfree = free_clusters;
    buf->f_bavail = free_clusters;
    return 0;
}

}
