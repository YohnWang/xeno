# littlefs 适配层

`xeno::littlefs` 把一个 littlefs 卷接到 VFS 的 `ifs` 接口上。一个对象对应
一个卷，没有类似 FatFs 的全局盘号；块设备回调、几何参数和缓存都来自构造时
传入的 `lfs_config`。

`lfs_t`、`lfs_file_t`、`lfs_dir_t` 留在实现里，上层通过 VFS 的 `open`、
`read`、`stat`、`readdir` 等接口访问。

## 配置

公共头包含 `lfs.h`，直接使用 littlefs 的结构：

```cpp
lfs_config cfg{};
cfg.read = my_read;
cfg.prog = my_prog;
cfg.erase = my_erase;
cfg.sync = my_sync;
cfg.context = &my_device;

cfg.read_size = 16;
cfg.prog_size = 16;
cfg.block_size = 512;
cfg.block_count = 1024;
cfg.block_cycles = 500;
cfg.cache_size = 64;
cfg.lookahead_size = 16;
```

`read`、`prog`、`erase`、`sync` 按 littlefs 的约定返回 0 或负的
`LFS_ERR_*`。`read_buffer`、`prog_buffer`、`lookahead_buffer` 可以指向静态
内存；留空时由 littlefs 的分配器分配。

适配层会复制 `lfs_config`，但 `context` 和其中的缓冲区地址仍由调用方保证
在卷使用期间有效。普通文件的缓存由 littlefs 的分配器分配，默认是 `malloc`，
也可以用 `LFS_MALLOC`/`LFS_FREE` 换成别的实现；适配层不支持
`LFS_NO_MALLOC`。

littlefs 的编译选项通过目标定义设置：

```cmake
target_compile_definitions(xeno_filesystem_littlefs PUBLIC
    LFS_NO_DEBUG
)
```

影响 `lfs.h` 中结构布局或可用接口的选项必须用 `PUBLIC`，否则应用和库看到
的 littlefs 配置会不一致。适配层内部的锁已经串行化同一卷的操作，不需要
`LFS_THREADSAFE`。需要写入、删除和重命名接口，不支持 `LFS_READONLY`。

适配层自己的文件句柄和其他 `ifile` 一样用 `new` 创建。

## 挂载和使用

```cpp
#include<xeno/filesystem.h>
#include<xeno/littlefs.h>

xeno::littlefs fs{cfg};
if(fs.format() < 0)
{
    // 首次使用时格式化，失败原因看 errno
}

if(fs.mount() < 0)
{
    // 介质无效或没有 littlefs 文件系统
}

if(__vfs.mount(fs, "/flash") < 0)
{
    // 挂载点已存在等
}
```

`format()` 只能在未挂载时调用，完成后仍然是未挂载状态，需要再 `mount()`。
`umount()` 会关闭仍打开的普通文件，释放文件缓存，然后卸载卷，但保留 VFS
挂载点。旧的文件句柄之后读写返回 `ENODEV`，关闭时只释放 fd；重新插卡或
重新初始化后再次 `mount()` 就可以继续使用同一个对象。

应用需要链接 `xeno_filesystem_littlefs`：

```cmake
target_link_libraries(app PRIVATE xeno_filesystem_littlefs)
```

## 行为说明

- 目录在打开时做快照，关闭底层 `lfs_dir_t`，之后由 `dirfile` 管理游标。
  littlefs 返回的 `.` 和 `..` 原样保留。
- 文件位置由 littlefs 维护，支持越过末尾定位和追加；截断加长时 littlefs
  会自动补零并保持当前位置，不需要适配层手动读写。
- 没有 inode、权限和时间戳：`st_ino` 为 0，目录和文件使用固定的 0755 和
  0644，`st_blksize` 取 `cache_size`。
- 打开中的文件不能删除，也不能作为重命名源；包含打开文件的目录不能重命名，
  打开中的目标也不能被替换，均返回 `EBUSY`。
- 其余重命名直接交给 `lfs_rename`，已存在的同类型目标由 littlefs 原子替换。
- 同一卷的所有 littlefs 调用由卷内互斥锁串行化，不同卷互不阻塞。
