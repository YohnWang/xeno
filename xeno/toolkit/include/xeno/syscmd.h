#pragma once

#include<cerrno>
#include<charconv>
#include<cstdint>
#include<cstdio>
#include<cstring>
#include<string>
#include<string_view>
#include<utility>
#include<vector>

#include<dirent.h>
#include<fcntl.h>
#include<malloc.h>
#include<sys/reboot.h>
#include<sys/stat.h>
#include<unistd.h>

#include<xeno/argsparser.h>
#include<xeno/filesystem.h>
#include<xeno/port.h>
#include<xeno/shell.h>

namespace xeno::syscmd_detail
{

// syscmd 维护一个用户态当前目录；所有路径在进入 VFS 前都转成绝对路径。
inline std::string& __cwd()
{
    static std::string cwd = "/";
    return cwd;
}

inline std::string absolute(std::string_view path)
{
    if(!path.empty() && path.front() == '/')
        return std::string{xeno::path{path}};

    std::string s = __cwd();
    if(s != "/")
        s.push_back('/');
    s.append(path);
    return std::string{xeno::path{s}};
}

inline std::string join(const std::string &dir, std::string_view name)
{
    std::string s = dir;
    if(s != "/")
        s.push_back('/');
    s.append(name);
    return std::string{xeno::path{s}};
}

inline void report(const char *cmd, std::string_view path)
{
    std::printf("%s: %.*s: %s\n", cmd, (int)path.size(), path.data(), std::strerror(errno));
}

// 0=继续执行，1=已处理（help），-1=解析错误
inline int parse_args(argsparser &parser, int argc, const char *argv[])
{
    switch(parser.parse(argc, argv))
    {
    case argsparser::status::ok:
        return 0;
    case argsparser::status::help:
        return 1;
    case argsparser::status::error:
        parser.print_error();
        return -1;
    }
    return -1;
}

inline std::string mode_string(mode_t mode)
{
    std::string s = "----------";
    if(S_ISDIR(mode)) s[0] = 'd';
    else if(S_ISCHR(mode)) s[0] = 'c';
    else if(S_ISBLK(mode)) s[0] = 'b';
    else if(S_ISFIFO(mode)) s[0] = 'p';
    else if(S_ISLNK(mode)) s[0] = 'l';
    else if(S_ISSOCK(mode)) s[0] = 's';

    constexpr char rwx[] = "rwxrwxrwx";
    for(int i = 0; i < 9; i++)
        if(mode & (0400 >> i))
            s[i + 1] = rwx[i];
    return s;
}

// 以 1024 为底格式化字节数；iec 为真时用 B/Ki/Mi，否则用 K/M/G（Linux ls/free 各自风格）。
inline std::string human_size(uint64_t n, bool iec = false)
{
    static constexpr const char *plain[] = {"", "K", "M", "G", "T", "P"};
    static constexpr const char *iec_units[] = {"B", "Ki", "Mi", "Gi", "Ti", "Pi"};
    const char *const *units = iec ? iec_units : plain;

    uint64_t unit = 1;
    unsigned u = 0;
    while(u + 1 < 6 && n / unit >= 1024)
    {
        unit *= 1024;
        ++u;
    }

    char buf[24];
    char *p = buf;
    if(u == 0)
    {
        p = std::to_chars(p, buf + sizeof buf, n).ptr;
    }
    else
    {
        uint64_t whole = n / unit;
        uint64_t tenths = ((n % unit) * 10 + unit / 2) / unit;
        if(whole < 10)
        {
            p = std::to_chars(p, buf + sizeof buf, whole).ptr;
            *p++ = '.';
            p = std::to_chars(p, buf + sizeof buf, tenths).ptr;
        }
        else
        {
            if(tenths >= 5)
                ++whole;
            p = std::to_chars(p, buf + sizeof buf, whole).ptr;
        }
    }
    std::string s(buf, p);
    s += units[u];
    return s;
}

inline std::string size_text(uint64_t n, bool human)
{
    if(human)
        return human_size(n, true);
    char buf[24];
    char *p = std::to_chars(buf, buf + sizeof buf, n).ptr;
    return std::string(buf, p);
}

inline int cmd_ls(int argc, const char *argv[])
{
    bool long_format = false;
    bool show_all = false;
    bool human = false;
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("-l", "--long").flag().help("long listing")
        .action([&]{ long_format = true; });
    parser.add_argument("-a", "--all").flag().help("include entries starting with .")
        .action([&]{ show_all = true; });
    parser.add_argument("-h", "--human-readable").flag().help("human-readable sizes")
        .action([&]{ human = true; });
    parser.add_argument("path").any_args().help("files or directories")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;
    if(paths.empty())
        paths.push_back(".");

    bool multi = paths.size() > 1;
    int rc = 0;

    for(auto v: paths)
    {
        std::string ap = absolute(v);
        struct stat sb;
        if(__vfs.stat(ap.c_str(), &sb) < 0)
        {
            report("ls", ap);
            rc = 1;
            continue;
        }

        if(!S_ISDIR(sb.st_mode))
        {
            if(long_format && human)
                std::printf("%s %8s %.*s\n", mode_string(sb.st_mode).c_str(),
                            human_size(sb.st_size).c_str(), (int)v.size(), v.data());
            else if(long_format)
                std::printf("%s %8ld %.*s\n", mode_string(sb.st_mode).c_str(),
                            (long)sb.st_size, (int)v.size(), v.data());
            else
                std::printf("%.*s\n", (int)v.size(), v.data());
            continue;
        }

        DIR *d = opendir(ap.c_str());
        if(d == nullptr)
        {
            report("ls", ap);
            rc = 1;
            continue;
        }
        if(multi)
            std::printf("%.*s:\n", (int)v.size(), v.data());

        std::vector<std::string> names;
        dirent *e;
        while((e = readdir(d)) != nullptr)
        {
            if(!show_all && e->d_name[0] == '.')
                continue;
            names.emplace_back(e->d_name);
        }
        closedir(d);

        for(auto &name: names)
        {
            if(!long_format)
            {
                std::printf("%s  ", name.c_str());
                continue;
            }

            struct stat es;
            if(__vfs.stat(join(ap, name).c_str(), &es) == 0)
            {
                if(human)
                    std::printf("%s %8s %s\n", mode_string(es.st_mode).c_str(),
                                human_size(es.st_size).c_str(), name.c_str());
                else
                    std::printf("%s %8ld %s\n", mode_string(es.st_mode).c_str(),
                                (long)es.st_size, name.c_str());
            }
            else
                std::printf("?         %s\n", name.c_str());
        }
        if(!long_format && !names.empty())
            std::printf("\n");
        if(multi)
            std::printf("\n");
    }
    return rc;
}

inline int cmd_cat(int argc, const char *argv[])
{
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("file").some_args().help("files to print")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    int rc = 0;
    for(auto v: paths)
    {
        std::string ap = absolute(v);
        int fd = __vfs.open(ap.c_str(), O_RDONLY);
        if(fd < 0)
        {
            report("cat", ap);
            rc = 1;
            continue;
        }

        char buf[256];
        for(;;)
        {
            auto n = __vfs.read(fd, buf, sizeof buf);
            if(n < 0)
            {
                report("cat", ap);
                rc = 1;
                break;
            }
            if(n == 0)
                break;
            std::fwrite(buf, 1, (size_t)n, stdout);
        }
        __vfs.close(fd);
    }
    std::fflush(stdout);
    return rc;
}

inline int cmd_touch(int argc, const char *argv[])
{
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("path").some_args().help("files to create")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    int rc = 0;
    for(auto v: paths)
    {
        std::string ap = absolute(v);
        struct stat sb;
        if(__vfs.stat(ap.c_str(), &sb) == 0)
            continue; // 没有时间戳可更新，存在即成功

        int fd = __vfs.open(ap.c_str(), O_CREAT | O_WRONLY);
        if(fd < 0)
        {
            report("touch", ap);
            rc = 1;
            continue;
        }
        __vfs.close(fd);
    }
    return rc;
}

inline int make_tree(const std::string &path)
{
    xeno::path p{path};
    if(p.is_root())
        return 0;

    std::vector<std::string> chain;
    while(!p.is_root())
    {
        chain.push_back(std::string{p});
        p = p.parent_path();
    }

    for(auto it = chain.rbegin(); it != chain.rend(); ++it)
    {
        if(__vfs.mkdir(it->c_str(), 0755) == 0)
            continue;
        if(errno != EEXIST)
        {
            report("mkdir", *it);
            return -1;
        }

        struct stat sb;
        if(__vfs.stat(it->c_str(), &sb) < 0 || !S_ISDIR(sb.st_mode))
        {
            report("mkdir", *it);
            return -1;
        }
    }
    return 0;
}

inline int cmd_mkdir(int argc, const char *argv[])
{
    bool parents = false;
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("-p", "--parents").flag().help("create parent directories")
        .action([&]{ parents = true; });
    parser.add_argument("path").some_args().help("directories to create")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    int rc = 0;
    for(auto v: paths)
    {
        std::string ap = absolute(v);
        if(parents)
        {
            if(make_tree(ap) < 0)
                rc = 1;
            continue;
        }
        if(__vfs.mkdir(ap.c_str(), 0755) < 0)
        {
            report("mkdir", ap);
            rc = 1;
        }
    }
    return rc;
}

inline int remove_path(const std::string &path, bool recursive, bool force)
{
    struct stat sb;
    if(__vfs.stat(path.c_str(), &sb) < 0)
    {
        if(force && errno == ENOENT)
            return 0;
        report("rm", path);
        return -1;
    }

    if(!S_ISDIR(sb.st_mode))
    {
        if(__vfs.unlink(path.c_str()) < 0)
        {
            report("rm", path);
            return -1;
        }
        return 0;
    }

    if(!recursive)
    {
        std::printf("rm: %s: is a directory\n", path.c_str());
        return -1;
    }

    DIR *d = opendir(path.c_str());
    if(d == nullptr)
    {
        report("rm", path);
        return -1;
    }

    // 先收集名字再关闭目录，避免边遍历边删除
    std::vector<std::string> names;
    dirent *e;
    while((e = readdir(d)) != nullptr)
        if(std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0)
            names.emplace_back(e->d_name);
    closedir(d);

    int rc = 0;
    for(auto &name: names)
        if(remove_path(join(path, name), true, force) < 0)
            rc = -1;

    if(__vfs.rmdir(path.c_str()) < 0)
    {
        report("rm", path);
        rc = -1;
    }
    return rc;
}

inline int cmd_rm(int argc, const char *argv[])
{
    bool recursive = false;
    bool force = false;
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("-r", "--recursive").flag().help("remove directories recursively")
        .action([&]{ recursive = true; });
    parser.add_argument("-f", "--force").flag().help("ignore missing files")
        .action([&]{ force = true; });
    parser.add_argument("path").some_args().help("files or directories to remove")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    int rc = 0;
    for(auto v: paths)
        if(remove_path(absolute(v), recursive, force) < 0)
            rc = 1;
    return rc;
}

inline int cmd_cd(int argc, const char *argv[])
{
    std::vector<std::string_view> paths;

    argsparser parser;
    parser.add_argument("path").any_args().help("directory to enter")
        .action([&](std::string_view v){ paths.push_back(v); });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;
    if(paths.size() > 1)
    {
        std::printf("cd: too many arguments\n");
        return 2;
    }

    std::string target = paths.empty() ? "/" : absolute(paths[0]);
    struct stat sb;
    if(__vfs.stat(target.c_str(), &sb) < 0)
    {
        report("cd", target);
        return 1;
    }
    if(!S_ISDIR(sb.st_mode))
    {
        std::printf("cd: %s: not a directory\n", target.c_str());
        return 1;
    }

    __cwd() = std::move(target);
    return 0;
}

inline int cmd_pwd(int argc, const char *argv[])
{
    argsparser parser;
    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    std::printf("%s\n", __cwd().c_str());
    return 0;
}

inline int cmd_free(int argc, const char *argv[])
{
    bool human = false;

    argsparser parser;
    parser.add_argument("-h", "--human").flag().help("human-readable sizes")
        .action([&]{ human = true; });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    size_t total = __malloc_buf_size();
    struct mallinfo mi = mallinfo();
    size_t used = mi.uordblks;
    size_t avail = total - used;

    std::printf("%-4s %10s %10s %10s %10s %10s %6s %10s\n",
                "", "total", "used", "free", "arena", "fordblks", "nfree", "top");
    if(human)
        std::printf("%-4s %10s %10s %10s %10s %10s %6lu %10s\n",
                    "Mem:", human_size(total, true).c_str(),
                    human_size(used, true).c_str(), human_size(avail, true).c_str(),
                    human_size(mi.arena, true).c_str(),
                    human_size(mi.fordblks, true).c_str(), (unsigned long)mi.ordblks,
                    human_size(mi.keepcost, true).c_str());
    else
        std::printf("%-4s %10lu %10lu %10lu %10lu %10lu %6lu %10lu\n",
                    "Mem:", (unsigned long)total, (unsigned long)used, (unsigned long)avail,
                    (unsigned long)mi.arena, (unsigned long)mi.fordblks,
                    (unsigned long)mi.ordblks, (unsigned long)mi.keepcost);
    return 0;
}

inline int cmd_mount(int argc, const char *argv[])
{
    argsparser parser;
    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    auto mounts = __vfs.mounts();
    std::printf("%-20s %s\n", "MOUNTPOINT", "TYPE");
    for(auto &m: mounts)
        std::printf("%-20s %s\n", m.path.c_str(), m.type.c_str());
    return 0;
}

inline int cmd_df(int argc, const char *argv[])
{
    bool human = false;

    argsparser parser;
    parser.add_argument("-h", "--human").flag().help("human-readable sizes")
        .action([&]{ human = true; });

    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    auto mounts = __vfs.mounts();
    std::printf("%-20s %-8s %10s %10s %10s %4s\n",
                "MOUNTPOINT", "TYPE", "SIZE", "USED", "AVAIL", "USE%");
    for(auto &m: mounts)
    {
        xeno::statfs s{};
        if(__vfs.statfs(m.path.c_str(), &s) < 0)
        {
            std::printf("%-20s %-8s %10s %10s %10s %4s\n",
                        m.path.c_str(), m.type.c_str(), "-", "-", "-", "-");
            continue;
        }

        uint64_t used_blocks = s.f_blocks >= s.f_bfree
            ? s.f_blocks - s.f_bfree : 0;
        uint64_t avail_blocks = s.f_bavail;
        uint64_t denom = used_blocks + avail_blocks;
        unsigned pct = denom != 0
            ? (unsigned)(used_blocks * 100 / denom) : 0;

        std::string total = size_text(s.f_blocks * s.f_bsize, human);
        std::string used = size_text(used_blocks * s.f_bsize, human);
        std::string avail = size_text(avail_blocks * s.f_bsize, human);
        std::printf("%-20s %-8s %10s %10s %10s %3u%%\n",
                    m.path.c_str(), m.type.c_str(),
                    total.c_str(), used.c_str(), avail.c_str(), pct);
    }
    return 0;
}

inline int cmd_reboot(int argc, const char *argv[])
{
    argsparser parser;
    int st = parse_args(parser, argc, argv);
    if(st != 0)
        return st < 0 ? 2 : 0;

    if(::reboot(RB_AUTOBOOT) < 0)
    {
        report("reboot", "/dev/reboot");
        return 1;
    }
    return 0;
}

} // namespace xeno::syscmd_detail

namespace xeno
{

// 把文件系统相关命令注册到默认 shell；可重复调用。
inline void syscmd_init()
{
    static bool initialized = false;
    if(initialized)
        return;
    initialized = true;

    struct command
    {
        const char *name;
        int (*function)(int, const char *[]);
    };

    static constexpr command commands[] = {
        {"ls",    syscmd_detail::cmd_ls},
        {"cat",   syscmd_detail::cmd_cat},
        {"touch", syscmd_detail::cmd_touch},
        {"mkdir", syscmd_detail::cmd_mkdir},
        {"rm",    syscmd_detail::cmd_rm},
        {"cd",    syscmd_detail::cmd_cd},
        {"pwd",   syscmd_detail::cmd_pwd},
        {"free",  syscmd_detail::cmd_free},
        {"mount", syscmd_detail::cmd_mount},
        {"df",    syscmd_detail::cmd_df},
        {"reboot", syscmd_detail::cmd_reboot},
    };

    for(auto &cmd: commands)
        shell_add(cmd.name, cmd.function);
}

}
