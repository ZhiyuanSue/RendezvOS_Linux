# execve 实现状态

> **Phase**: 3（程序执行）  
> **Last updated**: 2026-12-03（对代码 + busybox gate 核对）  
> **Design**: [`SYSCALL_USER_RETURN_AND_EXECVE.md`](SYSCALL_USER_RETURN_AND_EXECVE.md)  
> **Roadmap**: [`SYSCALLS.md`](SYSCALLS.md) · **Index**: [`PROGRESS.md`](PROGRESS.md) · **Next**: [`NEXT_PLAN.md`](NEXT_PLAN.md)

---

## Summary

| Area | x86_64 | aarch64 | Notes |
|------|--------|---------|-------|
| Syscall wired | ✅ | ✅ | `syscall_entry.c` → `sys_execve` |
| Embedded program_map | ❌ | ❌ | **已删除**；仅 rootfs.cpio / VFS |
| argv on user stack | ✅ | ✅ | `linux_exec_build_initial_stack` |
| aarch64 x0/x1 at exec | ✅ | ✅ | 入口 `x0=0`；argc/argv 只在栈上 |
| envp | ❌ | ❌ | `sys_execve`：`(void)user_envp`；栈上仅 envp NULL |
| auxv | ✅ | ✅ | `AT_PHDR`…`AT_PAGESZ`/`AT_HWCAP`/`AT_RANDOM`/`AT_EXECFN`/`AT_NULL` |
| de_thread before exec | ❌ | ❌ | 多线程进程 exec **不安全**；`run_all` 未挡 |
| post-exec reset | ⚠️ | ⚠️ | `linux_exec_reset_proc_state`：caught→DFL、pending 清、fs reset、brk；SIG_IGN 保留 |
| FS path (open + load) | ✅ | ✅ | `vfs_exec_load` / page_slice；busybox PID1 依赖 |
| shebang / PT_INTERP | ❌ | ❌ | M3 / 动态链接；非当前 gate |
| Boot / PID1 | ✅ | ✅ | `linux_exec_replace_image("/init")` + Path B |

---

## Verified

| 路径 | 证据 |
|------|------|
| 历史 harness #03/#43/#52 | execve / echo 类 |
| FS exec | #8 等 + initramfs |
| busybox | `/init` → `run_all`；x86 **52/52** |

**未专门验证**: 多线程进程上 exec；依赖非空 envp 的程序；`PT_INTERP`。

---

## Implemented（现行调用链）

1. 拷贝 filename + argv（`linux_mm_load_from_user`）  
2. 解析镜像：**VFS / cpio slice**（无 embedded fallback）  
3. ELF 头检查 **先于** `vspace_clear`  
4. TLB quiesce → `vspace_clear_user_mappings` → `load_elf_to_vs`  
5. 用户栈 + auxv builder  
6. `linux_exec_reset_proc_state`（signal + fs + heap）  
7. Path A `arch_syscall_set_user_return`；成功路径跳过信号投递  

---

## Gaps

| 项 | 状态 | 何时做 |
|----|------|--------|
| envp | ❌ | 程序需要时（小改，compat-only） |
| de_thread | ❌ | 多线程 exec 测例 / GOALS §3.1；**勿因「Phase 3 进行中」插队** |
| shebang / `PT_INTERP` | ❌ | M3 |
| 真 CSPRNG for `AT_RANDOM` | ⚠️ | core `rand*` / `getrandom` 已有路径；加强另议 |

---

## Design notes（仍有效）

- **Same PID**: 勿再次 `register_process`。  
- clear 前失败可返回；clear 后失败 → abort。  
- aarch64：勿把 argc/argv 塞进入口寄存器。  
- x86_64：成功路径须清 `syscall_ctx->rdx`（旧 envp 指针当 `rtld_fini`）。  

---

## Next（相对全局规划）

默认主线已是 **Phase 5 / M3**（见 [`NEXT_PLAN.md`](NEXT_PLAN.md)）。本文件缺口按需插入，不单独构成「下一阶段」。
