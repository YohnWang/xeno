# FatFs 适配层

`xeno::fatfs` 把一个挂载好的 FAT 卷接到 VFS 的 `ifs` 接口上。FatFs 的
`FIL`、`DIR`、`FATFS` 都藏在实现里，上层只通过 `open`、`read`、`stat`、
`readdir` 等 VFS 接口访问。块设备读写由 FatFs 的 `diskio` 接口负责，适配层
不关心介质类型。

一个 `xeno::fatfs` 对象对应一个逻辑卷。挂载多个 FAT 卷时，每个卷各用一个
对象，并给它们不同的卷号。

## 目录

- `fatfs.cc`、`include/xeno/fatfs.h`：VFS 适配层。
- `fatfs-R0.16`：FatFs 源码和默认的 `ffconf.h`。它不提供 `diskio` 和
  `get_fattime`。

## 配置 FatFs

FatFs 自带默认的 `fatfs-R0.16/ffconf.h`，不配置时直接使用这些值。每个选项
都用 `#ifndef` 包住，所以可以在应用里用编译定义覆盖，不需要修改这个文件。
配置头文件中的 `FFCONF_DEF` 必须与 FatFs 版本匹配，当前是 80386。

在应用的 CMake 里，`xeno` 被 `add_subdirectory` 之后、开始构建之前配置
`xeno_filesystem_fatfs`：

```cmake
target_compile_definitions(xeno_filesystem_fatfs PRIVATE
    FF_USE_LFN=3
    FF_LFN_UNICODE=2
    FF_CODE_PAGE=437
    FF_VOLUMES=2
)
```

这里用到了 `target_compile_definitions` 这类 `target_*` 函数。定义作用于
`ff.c`、`ffunicode.c` 和 `fatfs.cc`，三者必须看到同一份配置。字符串选项
（如 `FF_VOLUME_STRS`）要注意 CMake 的引号和逗号转义，一般保持默认即可。

也可以直接提供一份完整的 `ffconf.h`。FatFs 用 `<ffconf.h>` 查找配置头，
所以把自己的配置目录放到 `xeno_filesystem_fatfs` 的 include 路径最前面就会
覆盖内部默认文件：

```cmake
target_include_directories(xeno_filesystem_fatfs BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fatfs_config
)
```

没有提供外部文件时，会使用 `fatfs-R0.16/ffconf.h`。外部配置头同样要定义与
FatFs 版本匹配的 `FFCONF_DEF`，并给出 `ff.c` 会用到的全部选项；它整体替代
默认配置，不会和默认配置合并。

几个和适配层有关的选项：

- `FF_FS_READONLY` 必须为 0，`FF_FS_MINIMIZE` 必须为 0，适配层要用到
  `f_write`、`f_stat`、`f_truncate`、`f_rename`、目录 API 等接口。
- `FF_FS_REENTRANT` 保持 0。适配层用一把全局锁串行化所有 FatFs 调用，不需要
  FatFs 自己的同步函数；启用它还要额外实现 `ffsystem.c` 要求的锁接口。
- `FF_VOLUMES` 是可用逻辑卷数，最多为 10。每个 `xeno::fatfs` 的卷号必须小于
  它，而且不能重复。
- `FF_USE_LFN` 默认为 0，只能看到 8.3 文件名。要支持长文件名需要开启它；
  路径按 `TCHAR` 原样传递，所以同时要选 UTF-8（`FF_LFN_UNICODE=2`），或者
  保持单字节编码。适配层要求 `sizeof(TCHAR) == 1`，UTF-16/UTF-32 配置会在
  编译时被拒绝。
- `FF_MAX_SS` 决定适配层填给 `st_blksize` 的扇区大小，默认 512。

## 实现 diskio

FatFs 需要下面这些 C 函数，最终链接进应用即可：

```c
DSTATUS disk_initialize(BYTE pdrv);
DSTATUS disk_status(BYTE pdrv);
DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count);
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count);
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff);
```

`pdrv` 是 FatFs 传给底层驱动的物理盘号。没有启用 `FF_MULTI_PARTITION` 时，
它通常就等于逻辑卷号；有分区表时由 `VolToPart` 决定。`disk_ioctl` 至少要
支持 `GET_SECTOR_COUNT`、`GET_SECTOR_SIZE` 和 `GET_BLOCK_SIZE`，有写入时需要
`CTRL_SYNC`。`FF_FS_NORTC` 为 0 时还要实现 `get_fattime()`，或者在配置里
关闭 RTC 支持。

仓库里的 `fatfs-R0.16/diskio.c` 是 FatFs 自带的骨架，引用了示例的
`platform.h` 和 `storage.h`，不要原样加入目标。

## 挂载和使用

应用需要链接 `xeno_filesystem_fatfs`，并把 `diskio` 实现加入最终目标：

```cmake
target_link_libraries(app PRIVATE xeno_filesystem_fatfs)
```

```cpp
#include<xeno/filesystem.h>
#include<xeno/fatfs.h>

xeno::filesystem_init();

xeno::fatfs sd{0};
if(sd.mount() < 0)
{
    // errno 说明失败原因
}

if(__vfs.mount(sd, "/sd") < 0)
{
    // 挂载点已经存在等
}
```

`mount()` 会立即调用 `f_mount` 读取卷信息，所以无效介质或没有文件系统的卷
在这一步返回失败。它必须在 `vfs().mount()` 之前调用。对象析构时会卸载卷。

运行中可以调用 `umount()` 卸载卷，VFS 上的挂载点仍然保留。旧的普通文件
句柄会失效，之后的读写返回 `ENODEV`，关闭时只释放 fd，不再调用 `f_close`；
重新插卡后再次 `mount()` 就可以挂载新卡。`umount()` 不会刷新仍打开的文件，
正常弹出前应先 `sync` 或关闭文件。SD 卡检测和插入、拔出后的调用时机由
`diskio` 和应用自己的任务决定。

挂载后就可以通过 VFS 使用普通的文件接口，例如 `open("/sd/LOG.TXT", ...)`、
`stat`、`readdir` 等。适配层传给 FatFs 的路径总是带卷号，不依赖 FatFs 当前
目录，因此多个卷之间互不影响。

多卷时每个对象要有不同的卷号：

```cpp
xeno::fatfs sd0{0};
xeno::fatfs sd1{1};
```

两个对象使用同一个卷号时，后一个 `mount()` 返回 `EBUSY`。

## 行为说明

- 目录在打开时做快照，之后关闭 FatFs 的 `DIR`。`readdir`、`lseek` 只操作
  句柄自己的游标，和 `ramfs` 的行为一致。
- 文件偏移量由适配层保存，`lseek` 可以越过文件末尾。`truncate` 加长文件时会
  实际写入零，因为 FatFs 越过末尾定位不会扩展文件。
- FAT 没有 inode，`st_ino` 填 0；只会映射目录属性和只读属性，时间戳暂不
  转换。
- 打开中的文件不能删除，也不能作为重命名的源，返回 `EBUSY`。FAT 不支持
  “删除后已打开的文件继续访问”。
- 重命名替换已存在的目标时，先删除目标再调用 `f_rename`。这一步不是原子
  操作，删除后改名失败无法恢复目标。
- 适配层用一把进程级互斥锁包住所有 FatFs 调用，多个卷也共用这把锁。不要
  在别的线程里绕过适配层直接调用 FatFs，除非自己使用同一把锁。
