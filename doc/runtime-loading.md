# 运行期加载（M1）

状态：M1a/M1b 完成（2026-12-06）。代码在 `runtime/src/elf_loader.{h,c}` 与
`runtime/src/bundle_member.{h,c}`。

## 目标

模块的字节来自 **bundle 尾部**。旧的 `objcopy -O binary` → `child_image.h` 路径已经删掉：
它把每个 child 压进 root 的 `.rodata`，既占 root 的 128 KiB 映射预算，又有 4096 字节的
`image exceeds probe budget` 上限——任何真库都进不来。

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

## 为什么没有"RX 硬性要求"

内核只约束四件事（`zero/src/mm/memory/memory_object.c`）：

- 映射必须带 READ（x86 无法单独禁读）→ 段的形态只能是 R / RX / RW；
- W 与 X 同时出现 → `-EPERM`（`:449`）；
- 要 EXEC，该页必须已封 `EXEC_FINAL`（`:454`），而 `EXEC_FINAL` 自动附带
  `NO_WRITE`（`:1100`）→ 可执行页永远不可写；
- `map_into_process` 只装映射，不往目标 capability 表里装东西
  （`zero` 的 `src/kernel/memory/memory_capability.c:73`）→ 模块自己拿不到对象，
  无法再 seal / protect / unmap。

合起来得到的性质比"RX"更强：**段的形态在 root 映射那一刻就定型，之后模块改不动**。
所以 RELRO（写 → 封 → 映射）和 M2 的 `R_X86_64_RELATIVE` 都不是政策例外，是同一条顺序；
JIT（create → 写 → seal `EXEC_FINAL` → map RX）也不是例外——W^X 禁的是"同时"，不是"顺序"。

因此**不新增机制**：不加 `NO_EXEC` 封存、不给模块发 seal 权。前者只是在防"未来某个拿到
cap 的写法"（今天目标进程根本拿不到 cap），后者会把"形态定型"这条性质换掉。

判据上的依赖：`p_memsz > p_filesz` 的尾部由内核 `commit` 的清零
（`zero/src/mm/memory/memory_object.c:601`）满足 bss 语义——这不是 loader 做的，
别把它换成复用页。

## 尾块格式（producer = `tools/build.py :: bundle_tail`）

    bundle = [kernel 索引 + root 段字节][tail][trailer]

- `tail`：16 字节头（`ZONETAL0` + u16 版本 + u16 成员数）+ 每个成员 32 字节
  （`name[16]` / u64 offset / u64 size，offset 相对 tail 起点）+ 数据（8 字节对齐）；
- `trailer`：最后 32 字节（`ZONETAIL` + u64 tail_size + u32 count + u32 crc32），
  `tail_size` 只是尾巴自己的长度，所以 producer 不需要知道 bundle 前面有多长；
- root 侧 `ones_bundle_find(facts.bundle_address, facts.bundle_bytes, name, &member)`：
  读 trailer → 按 `tail_size` 反推 tail 起点 → 校验 magic/count/crc32 → 按名字取成员。
  CRC 用 ABI 里已有的 `crc32_update`，坏布局（越界 offset、count 不符、CRC 不符）全部拒绝。

内核完全不解释这些字节，它只把 bundle 映射进 root（`bundle_address`/`bundle_bytes`
在 bootstrap facts 里，本来就是给它自己的构造用的）。

## 子步骤与验收

- **M1a 用户态 loader**（已完成）
  `elf_plan()` + `elf_load()`；`tests/test_elf_loader.py` 9 条判据（1 正例 + 8 个坏镜像：
  W+X、entry 落 RW、entry 越过 filesz、filesz>memsz、machine 错、ET_DYN、两段重叠、段数超限）。
  红证人：去掉 W^X 判据 → `FAIL W+X accepted=1 wanted=0`。
- **M1b 字节来源与首个消费者**（已完成）
  成员目录进 bundle tail（见上）；`ps2-probe` 的 child/client、`fb-probe` 的 stats reader、
  `process_probe` 的 child 全部改成 `elf_load()`；`objcopy -O binary`、`*_image.h`、
  4096 字节预算一起删掉（旧的 `tests/device_claim_probe` 是设备 lane 的最后消费者，
  随 lane 一起退役）。`tests/test_bundle_member.py` 7 条判据钉住尾块：正例、名字缺失、
  trailer magic 坏、CRC 不符、成员越界、count 不符、bundle 比 trailer 还小、伪造 CRC。
  红证人：把 CRC 比较改成恒真 → `FAIL forged crc accepted=0 wanted=1`。
  读数：ps2-probe 两个成员 `child.elf` 9648 B / `client.elf` 5152 B，tail 14880 B，
  bundle 129120 B（root 段仍在 128 KiB 预算内）。
- **M1c 大模块**
  装 libos-terminal（host 实测 `ab_glyph` 变体 `.text ≈ 709 KiB`，默认 swash 变体 ≈ 3.35 MiB）；
  记录装载耗时与段数上限的真实读数。

## 不做

- 不做签名/哈希校验（信任=启动权）；
- 不做动态符号解析、PLT/GOT 修复；
- 不做 unload：模块生命周期 = 进程生命周期；
- 不做内核里的路径解析、目录缓存、名字查找。
