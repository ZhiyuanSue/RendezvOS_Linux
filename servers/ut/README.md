# servers/ut — Server 测例公共层

| 文件 | 职责 |
|------|------|
| `harness.*` | sync RPC、expect、wait |
| `runner.c` | `servers_ut_run_all()` |
| `coverage.h` | 各模块入站 opcode 清单 |
| `suite.h` | 各 `servers_ut_*_run` 声明 |
| `stubs.c` | `SERVER_UT=0` 时空 suite，默认镜像不链业务测例 |

业务测例在各模块目录：`servers/<module>/tests/test_msgs.c`（仅 `SERVER_UT=1` 编入）。
