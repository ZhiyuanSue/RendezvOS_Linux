# servers/ — kernel Servers（按模块）

```text
servers/
├── README.md
├── vfs/                 # VFS 中层 FSM + registry / mount / namespace / …
│   ├── vfs_server.c
│   ├── vfs_fsm_*.c
│   ├── vfs_backend*.c   # 共享 backend 契约与 IPC
│   └── tests/
├── blkdev/              # 块设备叶子 FSM
│   ├── vfs_backend_blkdev.c
│   └── tests/
├── fat32/               # FAT32 叶子 FSM + rofs
│   ├── vfs_backend_fat32.c
│   ├── fat32_rofs.*
│   └── tests/
├── cpio/                # initramfs leaf（coop）
│   ├── vfs_backend_cpio.c
│   ├── cpio_rofs.*
│   └── tests/
├── ramfs/               # ramfs leaf（coop）
│   ├── vfs_backend_ramfs.c
│   ├── ramfs_layer.*
│   └── tests/
├── clean/               # one-way THREAD_REAP / EXIT_NOTIFY
│   ├── clean_server.c
│   └── tests/
└── ut/                  # 测例公共 harness（非业务 Server）
    ├── harness.*
    ├── runner.c
    ├── coverage.h
    └── suite.h
```

跨模块头文件靠 Makefile `-I servers/{vfs,blkdev,fat32,cpio,ramfs,ut}`，源码里继续 `#include "vfs_backend.h"` / `"fat32_rofs.h"` 等短名。

## 测例

每个模块 `tests/test_msgs.c` 覆盖该 Server **全部入站 opcode**（清单：`ut/coverage.h`）。

```bash
make ARCH=x86_64 SERVER_UT=1 run
# 串口：[server_ut] ALL PASS
```

`SERVER_UT=1` → `-DLINUX_COMPAT_SERVER_UT=1`：链入 `servers/*/tests`，挂盘后跑 `servers_ut_run_all()`，再 poweroff（不 exec `/init`）。默认 `SERVER_UT=0`：不链测试源，`servers/ut/stubs.c` 提供空 suite，smoke 不跑 UT。

纪律：伪造下级回复走同一 inbox（`*_ut_inject` / nest），禁止直接调内部 finish。
