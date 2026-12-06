# 运行期加载（M1）

状态：ACTIVE（2026-12-06 起）。代码在 `runtime/src/elf_loader.{h,c}`。

## 目标

模块的字节来自 **bundle**，不再被 `objcopy -O binary` 压成 root `.rodata` 里的扁平数组
（现在每个 child 上限 4096 字节，超了构建直接报 `image exceeds probe budget`，任何真库都进不来）。

装载是**用户态机制**：解析、建对象、写字节、封写、映射、设入口都在 ones 这一侧完成。
内核只做两件事：提供 `MEMORY_CREATE` / `MEMORY_MAP` / `MEMORY_MAP_INTO_PROCESS` /
`MEMORY_SEAL` 原语，以及守住"任何映射都不许 W+X"（`memory_object` 对 `PROT_W|PROT_X`
返回 `-EPERM`）。不新增 syscall。

## 两条边界（维护者已确认）

1. **模块之间不共享符号表。** 只走 endpoint/handle：不做动态符号解析、不做 PLT、不导出
   内核或其它模块的符号。M1 只认 ET_EXEC；重定位留给 M2，且同样在用户态做（root 在映射
   前把 `R_X86_64_RELATIVE` 写进对象）。
2. **模块字节的信任 = bundle 的启动权。** 不做签名、不做哈希白名单：loader 不判断"这段字节
   是谁给的"，只判断"这段字节作为 ELF 是否装得下"。

## 分工

| 角色 | 职责 |
|---|---|
| 构建期 producer | 把成员 ELF 放进 bundle 的 opaque tail，并在 tail 里写一份**用户态定义**的成员目录（名字、偏移、长度） |
| root（运行期） | 解析目录、挑成员、`elf_plan()` 校验、`elf_load()` 组装、建 thread 并从 entry 起跑 |
| Kernel | 只提供原语与 W^X 不变量；**不解析 ELF、不认名字** |

名字、目录、ELF 解析都在用户态是有意的：内核里再出现一份"名字/格式 → 资源"的表，就是被删掉的
设备目录换了个皮。

## 原语（zero 侧，全部已存在）

| syscall | 用途 |
|---|---|
| `MEMORY_CREATE` | 建段对象（按段 `p_memsz`） |
| `SYSCALL_MEMORY_MAP` | 把段临时映射进自己，用来写入 `p_filesz` 字节 |
| `SYSCALL_MEMORY_SEAL` | 非可写段封写（`MEMORY_SEAL_NO_WRITE`） |
| `MEMORY_MAP_INTO_PROCESS` | 把段映射进 INERT 目标的 `p_vaddr`，带 `p_flags` 对应保护 |

## 校验（`elf_plan()`，host 单测钉住）

- ELF64 / LE / x86_64 / `ET_EXEC`；`e_phentsize == 56`；`1 <= e_phnum <= 8`；
- 每段：`p_filesz <= p_memsz`、`p_align` 为 0/1 或 2 的幂且同余、页对齐、段间不重叠；
- 保护位只接受 R / RX / RW；**W+X 一律拒绝**；
- 入口必须落在某个 RX 段的 file-backed 字节范围内；
- 段总映射不超过 `ELF_MAX_MAPPING_BYTES`。

`elf_load()` 失败时按段回滚（关闭已建对象），不留半个镜像。

## 子步骤与验收

- **M1a 用户态 loader**（已完成）
  `elf_plan()` + `elf_load()`；`tests/test_elf_loader.py` 9 条判据（1 正例 + 8 个坏镜像：
  W+X、entry 落 RW、entry 越过 filesz、filesz>memsz、machine 错、ET_DYN、两段重叠、段数超限）。
  红证人：去掉 W^X 判据 → `FAIL W+X accepted=1 wanted=0`。
- **M1b 字节来源与首个消费者**
  成员目录进 bundle tail；`ps2-probe` 的 child 改成 `elf_load()` 装载；删掉 `child_image.h`
  那条 objcopy 路径与 4 KiB 预算。
- **M1c 大模块**
  装 libos-terminal（host 实测 `ab_glyph` 变体 `.text ≈ 709 KiB`，默认 swash 变体 ≈ 3.35 MiB）；
  记录装载耗时与段数上限的真实读数。

## 不做

- 不做签名/哈希校验（信任=启动权）；
- 不做动态符号解析、PLT/GOT 修复；
- 不做 unload：模块生命周期 = 进程生命周期；
- 不做内核里的路径解析、目录缓存、名字查找。
