#include"xeno/littlefs.h"

#include"xeno/filesystem/dirfile.h"
#include"xeno/filesystem/path.h"

#include<algorithm>
#include<climits>
#include<cstdint>
#include<limits>
#include<mutex>
#include<string>
#include<string_view>
#include<vector>

namespace xeno
{

class littlefile;

struct littlefs_state
{
    lfs_t lfs{};
    lfs_config config{};
    std::mutex mutex;
    bool mounted = false;
    std::vector<littlefile*> open_files;
};

int error_for(int err)
{
    switch(err)
    {
    case LFS_ERR_OK: return 0;
    case LFS_ERR_NOENT: return ENOENT;
    case LFS_ERR_EXIST: return EEXIST;
    case LFS_ERR_NOTDIR: return ENOTDIR;
    case LFS_ERR_ISDIR: return EISDIR;
    case LFS_ERR_NOTEMPTY: return ENOTEMPTY;
    case LFS_ERR_BADF: return EBADF;
    case LFS_ERR_FBIG: return EFBIG;
    case LFS_ERR_INVAL: return EINVAL;
    case LFS_ERR_NOSPC: return ENOSPC;
    case LFS_ERR_NOMEM: return ENOMEM;
    case LFS_ERR_NAMETOOLONG: return ENAMETOOLONG;
    default: return EIO;
    }
}

int fail(int err)
{
    errno = error_for(err);
    return -1;
}

mode_t entry_mode(bool dir)
{
    return dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
}

void make_stat(const littlefs_state *state, struct stat *buf,
               mode_t mode, uint64_t size)
{
    *buf = {};
    buf->st_mode = mode;
    buf->st_nlink = S_ISDIR(mode) ? 2 : 1;
    buf->st_size = S_ISDIR(mode) ? 0 : (off_t)size;
    buf->st_blksize = (blksize_t)state->config.cache_size;
    buf->st_blocks = (off_t)((size + 511) / 512);
}

class littlefile final: public ifile
{
public:
    littlefs_state *state;
    lfs_file_t file{};
    std::string key;
    int flags;
    int fd = -1;
    bool attached = true;

    littlefile(littlefs *fs, littlefs_state *st, std::string path, int fl):
        ifile{fs}, state{st}, key{std::move(path)}, flags{fl} {}

    bool live_locked() const
    {
        return attached && state->mounted;
    }

    int open(const char *, int) override
    {
        fd = fd_alloc();
        return fd;
    }

    int close_locked();

    int close() override;
    int read(void *buf, size_t size) override;
    int write(const void *buf, size_t size) override;
    off_t lseek(off_t offset, int whence) override;
    int truncate(const char *, off_t length) override;
    int sync() override;
    int fstat(struct stat *buf) override;
};

class littledir final: public dirfile
{
public:
    littledir(xeno::ifs *fs, mode_t mode): dirfile{fs, mode, 0} {}
};

void remove_file_locked(littlefs_state *state, littlefile *f)
{
    auto it = std::find(state->open_files.begin(), state->open_files.end(), f);
    if(it != state->open_files.end())
        state->open_files.erase(it);
}

int littlefile::close_locked()
{
    if(!attached)
        return 0;

    int err = lfs_file_close(&state->lfs, &file);
    attached = false;
    remove_file_locked(state, this);
    return err;
}

int littlefile::close()
{
    int f = -1;
    int e = 0;
    {
        std::lock_guard _{state->mutex};
        if(fd == -1)
            return 0;
        f = fd;
        fd = -1;
        if(attached)
        {
            int err = close_locked();
            if(err < 0)
                e = error_for(err);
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

int littlefile::read(void *buf, size_t size)
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags & O_ACCMODE) == O_WRONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(size == 0)
        return 0;

    size_t limit = std::min(size, (size_t)INT_MAX);
    size_t total = 0;
    while(total < limit)
    {
        lfs_size_t chunk = (lfs_size_t)std::min<size_t>(
            limit - total, std::numeric_limits<lfs_size_t>::max());
        lfs_ssize_t r = lfs_file_read(&state->lfs, &file,
            static_cast<char*>(buf) + total, chunk);
        if(r < 0)
        {
            if(total > 0)
                return (int)total;
            return fail((int)r);
        }
        total += (size_t)r;
        if((size_t)r < chunk)
            break;
    }
    return (int)total;
}

int littlefile::write(const void *buf, size_t size)
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags & O_ACCMODE) == O_RDONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(size == 0)
        return 0;

    size_t limit = std::min(size, (size_t)INT_MAX);
    size_t total = 0;
    while(total < limit)
    {
        lfs_size_t chunk = (lfs_size_t)std::min<size_t>(
            limit - total, std::numeric_limits<lfs_size_t>::max());
        lfs_ssize_t r = lfs_file_write(&state->lfs, &file,
            static_cast<const char*>(buf) + total, chunk);
        if(r < 0)
        {
            if(total > 0)
                return (int)total;
            return fail((int)r);
        }
        total += (size_t)r;
        if((size_t)r < chunk)
            break;
    }
    return (int)total;
}

off_t littlefile::lseek(off_t offset, int whence)
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }

    int lwhence;
    switch(whence)
    {
    case SEEK_SET: lwhence = LFS_SEEK_SET; break;
    case SEEK_CUR: lwhence = LFS_SEEK_CUR; break;
    case SEEK_END: lwhence = LFS_SEEK_END; break;
    default:
        errno = EINVAL;
        return -1;
    }

    if(offset < (off_t)std::numeric_limits<lfs_soff_t>::min() ||
       offset > (off_t)std::numeric_limits<lfs_soff_t>::max())
    {
        errno = EOVERFLOW;
        return -1;
    }

    lfs_soff_t r = lfs_file_seek(&state->lfs, &file,
        (lfs_soff_t)offset, lwhence);
    if(r < 0)
        return fail((int)r);
    return (off_t)r;
}

int littlefile::truncate(const char *, off_t length)
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    if((flags & O_ACCMODE) == O_RDONLY)
    {
        errno = EBADF;
        return -1;
    }
    if(length < 0 || (uint64_t)length > (uint64_t)LFS_FILE_MAX)
    {
        errno = EINVAL;
        return -1;
    }

    int err = lfs_file_truncate(&state->lfs, &file, (lfs_off_t)length);
    return err < 0 ? fail(err) : 0;
}

int littlefile::sync()
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }
    int err = lfs_file_sync(&state->lfs, &file);
    return err < 0 ? fail(err) : 0;
}

int littlefile::fstat(struct stat *buf)
{
    std::lock_guard _{state->mutex};
    if(!live_locked())
    {
        errno = ENODEV;
        return -1;
    }

    lfs_soff_t size = lfs_file_size(&state->lfs, &file);
    if(size < 0)
        return fail((int)size);
    make_stat(state, buf, entry_mode(false), (uint64_t)size);
    return 0;
}

bool has_open_locked(const littlefs_state *state, std::string_view p)
{
    for(littlefile *f: state->open_files)
    {
        if(f->key == p)
            return true;
    }
    return false;
}

bool has_open_under_locked(const littlefs_state *state, std::string_view p)
{
    for(littlefile *f: state->open_files)
    {
        if(f->key == p)
            return true;
        if(f->key.size() > p.size() && f->key.starts_with(p))
        {
            if(p == "/" || f->key[p.size()] == '/')
                return true;
        }
    }
    return false;
}

int open_directory_locked(xeno::ifs *fs, littlefs_state *state,
                          const std::string &key, int flags)
{
    lfs_dir_t dir{};
    int err = lfs_dir_open(&state->lfs, &dir, key.c_str());
    if(err < 0)
        return fail(err);

    auto *d = new littledir{fs, S_IFDIR | 0755};
    lfs_info info{};
    for(;;)
    {
        int r = lfs_dir_read(&state->lfs, &dir, &info);
        if(r < 0)
        {
            lfs_dir_close(&state->lfs, &dir);
            delete d;
            return fail(r);
        }
        if(r == 0)
            break;
        bool is_dir = info.type == LFS_TYPE_DIR;
        d->add_entry(info.name, entry_mode(is_dir), 0);
    }

    err = lfs_dir_close(&state->lfs, &dir);
    if(err < 0)
    {
        delete d;
        return fail(err);
    }

    int fd = d->open("", flags);
    if(fd < 0)
        delete d;
    return fd;
}

littlefs::littlefs(const lfs_config &config):
    state_{std::make_unique<littlefs_state>()}
{
    state_->config = config;
}

littlefs::~littlefs()
{
    umount();
}

int littlefs::format()
{
    std::lock_guard _{state_->mutex};
    if(state_->mounted)
    {
        errno = EBUSY;
        return -1;
    }
    int err = lfs_format(&state_->lfs, &state_->config);
    return err < 0 ? fail(err) : 0;
}

int littlefs::mount()
{
    std::lock_guard _{state_->mutex};
    if(state_->mounted)
        return 0;
    int err = lfs_mount(&state_->lfs, &state_->config);
    if(err < 0)
        return fail(err);
    state_->mounted = true;
    return 0;
}

int littlefs::umount()
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
        return 0;

    int first = 0;
    while(!state_->open_files.empty())
    {
        littlefile *f = state_->open_files.back();
        int err = f->close_locked();
        if(first == 0 && err < 0)
            first = err;
    }

    int err = lfs_unmount(&state_->lfs);
    state_->mounted = false;
    if(first == 0)
        first = err;
    if(first < 0)
        return fail(first);
    return 0;
}

int littlefs::open(const char *pathname, int flags)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path p{pathname};
    std::string key = static_cast<std::string>(p);

    int acc = flags & O_ACCMODE;
    if(acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR)
    {
        errno = EINVAL;
        return -1;
    }
    bool writable = acc != O_RDONLY;

    lfs_info info{};
    bool exists = true;
    bool is_dir = p.is_root();
    if(!p.is_root())
    {
        int err = lfs_stat(&state_->lfs, key.c_str(), &info);
        if(err == LFS_ERR_NOENT)
            exists = false;
        else if(err < 0)
            return fail(err);
        else
            is_dir = info.type == LFS_TYPE_DIR;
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
            return open_directory_locked(this, state_.get(), key, flags);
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

    int lflags;
    switch(acc)
    {
    case O_RDONLY: lflags = LFS_O_RDONLY; break;
    case O_WRONLY: lflags = LFS_O_WRONLY; break;
    default: lflags = LFS_O_RDWR; break;
    }
    if(flags & O_CREAT)
        lflags |= LFS_O_CREAT;
    if((flags & O_CREAT) && (flags & O_EXCL))
        lflags |= LFS_O_EXCL;
    if(flags & O_TRUNC)
        lflags |= LFS_O_TRUNC;
    if(flags & O_APPEND)
        lflags |= LFS_O_APPEND;

    auto *f = new littlefile{this, state_.get(), key, flags};
    int err = lfs_file_open(&state_->lfs, &f->file, key.c_str(), lflags);
    if(err < 0)
    {
        delete f;
        return fail(err);
    }

    int fd = f->open("", flags);
    if(fd < 0)
    {
        int e = errno;
        lfs_file_close(&state_->lfs, &f->file);
        delete f;
        errno = e;
        return -1;
    }

    state_->open_files.push_back(f);
    return fd;
}

int littlefs::close(int fd)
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

int littlefs::mkdir(const char *pathname, mode_t)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path p{pathname};
    if(p.is_root())
    {
        errno = EEXIST;
        return -1;
    }
    std::string key = static_cast<std::string>(p);
    int err = lfs_mkdir(&state_->lfs, key.c_str());
    return err < 0 ? fail(err) : 0;
}

int littlefs::rmdir(const char *pathname)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path p{pathname};
    if(p.is_root())
    {
        errno = EBUSY;
        return -1;
    }

    std::string key = static_cast<std::string>(p);
    lfs_info info{};
    int err = lfs_stat(&state_->lfs, key.c_str(), &info);
    if(err < 0)
        return fail(err);
    if(info.type != LFS_TYPE_DIR)
    {
        errno = ENOTDIR;
        return -1;
    }

    err = lfs_remove(&state_->lfs, key.c_str());
    return err < 0 ? fail(err) : 0;
}

int littlefs::unlink(const char *pathname)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path p{pathname};
    if(p.is_root())
    {
        errno = EISDIR;
        return -1;
    }

    std::string key = static_cast<std::string>(p);
    lfs_info info{};
    int err = lfs_stat(&state_->lfs, key.c_str(), &info);
    if(err < 0)
        return fail(err);
    if(info.type == LFS_TYPE_DIR)
    {
        errno = EISDIR;
        return -1;
    }
    if(has_open_locked(state_.get(), key))
    {
        errno = EBUSY;
        return -1;
    }

    err = lfs_remove(&state_->lfs, key.c_str());
    return err < 0 ? fail(err) : 0;
}

int littlefs::rename(const char *oldpath, const char *newpath)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path op{oldpath};
    path np{newpath};
    if(op.is_root() || np.is_root())
    {
        errno = EBUSY;
        return -1;
    }

    std::string old_key = static_cast<std::string>(op);
    std::string new_key = static_cast<std::string>(np);
    lfs_info info{};
    int err = lfs_stat(&state_->lfs, old_key.c_str(), &info);
    if(err < 0)
        return fail(err);

    if(old_key == new_key)
        return 0;

    if(has_open_under_locked(state_.get(), old_key))
    {
        errno = EBUSY;
        return -1;
    }

    if(info.type == LFS_TYPE_DIR && new_key.size() > old_key.size() &&
       new_key.starts_with(old_key) && new_key[old_key.size()] == '/')
    {
        errno = EINVAL;
        return -1;
    }

    lfs_info dst{};
    err = lfs_stat(&state_->lfs, new_key.c_str(), &dst);
    if(err == 0 && has_open_under_locked(state_.get(), new_key))
    {
        errno = EBUSY;
        return -1;
    }
    if(err < 0 && err != LFS_ERR_NOENT)
        return fail(err);

    err = lfs_rename(&state_->lfs, old_key.c_str(), new_key.c_str());
    return err < 0 ? fail(err) : 0;
}

int littlefs::stat(const char *pathname, struct stat *buf)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    path p{pathname};
    if(p.is_root())
    {
        make_stat(state_.get(), buf, S_IFDIR | 0755, 0);
        return 0;
    }

    std::string key = static_cast<std::string>(p);
    lfs_info info{};
    int err = lfs_stat(&state_->lfs, key.c_str(), &info);
    if(err < 0)
        return fail(err);
    bool is_dir = info.type == LFS_TYPE_DIR;
    make_stat(state_.get(), buf, entry_mode(is_dir), info.size);
    return 0;
}

const char *littlefs::fs_type() const
{
    return "littlefs";
}

int littlefs::statfs(struct statfs *buf)
{
    std::lock_guard _{state_->mutex};
    if(!state_->mounted)
    {
        errno = ENODEV;
        return -1;
    }

    lfs_ssize_t used = lfs_fs_size(&state_->lfs);
    if(used < 0)
        return fail((int)used);

    uint64_t blocks = state_->lfs.block_count;
    uint64_t used_blocks = (uint64_t)used;
    if(used_blocks > blocks)
        used_blocks = blocks;

    *buf = {};
    buf->f_bsize = state_->config.block_size;
    buf->f_blocks = blocks;
    buf->f_bfree = blocks - used_blocks;
    buf->f_bavail = buf->f_bfree;
    return 0;
}

}
