# ONS-007-A firmware_service迁移审计

Zero部分仍为源码调查，不改Zero生产实现，不把候选接口视为已确认契约。ones已按`ONS-007-A1`建立host实验模型，尚未创建运行于Zero的firmware service。

## 当前真实调用链

```text
boot_env_with_firmware_tables()
  -> acpi_init()
     -> uacpi_initialize()
     -> dmar_runtime_capture()
  -> acpi_load_namespace()
     -> uacpi_namespace_load()
     -> uacpi_namespace_initialize()
     -> uacpi_set_interrupt_model(IOAPIC)
  -> acpi_discover_pci_topology()
     -> uacpi_namespace_for_each_child()
     -> pci_topology_snapshot_capture()
     -> device_graph_reconcile_pci()
     -> device_graph_attach_acpi_fact()
  -> device_catalog_bootstrap_publish_graph()
```

位置：`src/arch/x86_64/main.c:155-189`、`src/arch/x86_64/acpi/acpi.c:456-526`。

当前Kernel同时拥有：RSDP table handoff、uACPI initialization/namespace、PCI topology discovery、ACPI-to-PCI relation和Catalog graph publication。`firmware_service`尚未存在，不能把现有`acpi_runtime_device_graph()`或`uacpi_*`句柄当成ones可消费的接口。

## 已核实的Kernel-side OSL面

- Table与SystemMemory共用`uacpi_kernel_map()`；当前实现对direct-map page设置UC，`uacpi_kernel_unmap()`为空操作：`src/arch/x86_64/acpi/uacpi_binding.c:34-52`。
- `uacpi_kernel_sleep()`使用`clocksource_busywait()`；不能直接迁移为用户态阻塞语义：`uacpi_binding.c:116-126`。
- PCIConfig通过`uacpi_kernel_pci_device_open/read/write`访问PCI配置空间，并检查配置空间边界：`uacpi_binding.c:322-371`。这是一项高权限broker职责，不是普通firmware service可获得的ambient authority。
- SystemIO通过保存base/length的handle访问`io_read*/io_write*`，已有范围检查：`uacpi_binding.c:373-432`。迁移时必须把这个handle改成Kernel授予的scoped resource，而不是把端口值交给userspace自行解释。
- SCI/ACPI interrupt handler使用固定4槽表和IOAPIC route，安装/卸载位于`uacpi_binding.c:434-540`；`uacpi_kernel_schedule_work()`明确返回`UNIMPLEMENTED`：`uacpi_binding.c:543-560`。因此当前代码不能证明GPE/Notify异步worker已接通。
- ACPI namespace traversal只在`acpi_discover_pci_topology()`中消费，最终把validated facts附着到device graph：`acpi.c:493-519`。这条路径可作为迁移时保留的Kernel fact boundary，但不等于完整namespace已迁出。

## 必须先解决的矛盾

Kernel需要在启动早期独立验证RSDP、MADT、DMAR、MCFG等事实；完整AML namespace、OpRegion、GPE和Notify又不应继续留在Kernel可信闭包。直接搬uACPI会把当前Kernel OSL权限原样扩大到userspace；只交一份raw physical address则会让firmware service绕过Kernel authority。

## `ONS-007-A-MCFG`：第一确认切片（PROPOSED）

要解决的是所有权矛盾，不是先做新服务：PCI配置访问需要长期可用的ECAM范围，当前范围却保存在uACPI拥有的MCFG表里。`src/arch/x86_64/drv/bus/pci.c:15-24,37-75`保存表内指针并刻意不unref；`:26-34,98-103`运行期继续使用它。简单补unref会制造悬空指针，继续保留借用又让解释器table生命周期绑住PCI。

推荐思想：在当前Kernel启动路径从MCFG提取并验证最小owned事实，PCI只消费自己的不可变范围集合。事实至少表达segment、bus范围及ECAM地址；不保留`acpi_mcfg_allocation *`，不把raw table或uACPI类型变成PCI运行期契约。具体类型、存储策略与预算待源码时序调查后确定，不在这里先定一个任意固定数组上限。

候选执行链：现有table查找 → 完整结构/范围校验 → 准备owned集合 → 建立所需映射 → 发布可查找集合 → 释放table借用。只有完成准备才能使运行期查询看见新集合；这不自动保证映射操作可回滚，commit前硬件/mapping失败的处置须在精确契约中说明。

取舍：保留一份完整MCFG拷贝更接近机械搬迁，但会让PCI继续理解firmware布局，也不能直接收窄依赖；显式长期持有uACPI引用可说明当前生命周期，却不解决迁移依赖。推荐typed owned事实，是因为它恰好服务已有配置访问消费者，不需要新的snapshot ABI、provider registry或firmware进程。

拟保持的边界：

- 不新增公开ABI，不授予ones新的PIO/MMIO/PCI config authority，不迁移namespace、AML或SCI。
- 有合法ECAM范围时继续使用ECAM；没有覆盖范围的segment 0保持现有256-byte legacy config路径，非零segment不凭空获得fallback。
- 不能把“table不存在”与“table读取/验证失败”合并为允许fallback。当前`:39-40`对查找错误统一return，须先核uACPI真实错误类别；若需收紧失败分类，应明确作为本切片语义变化交维护者审查。
- 畸形长度、空allocation、非法范围、重叠、分配或预算失败均不得静默截断成较小可用集合。是否采用boot fatal及具体预算，精确候选仍待定；不把本页当已确认失败契约。

第一步授权范围建议仅为定向调查与精确候选：核对`pci_config_access_init_arch()`的调用时序、早期allocator、table查找错误语义、ECAM地址计算依据及现有测试入口；写出存储/发布/失败方案，按Zero治理完成适用独立复审后再交维护者确认实现。此前核实的借用问题不证明当前ECAM地址公式已经正确，本切片须避免将潜在问题原样固化进新类型。

未来验证（未运行）：host用合法多segment/bus范围、畸形长度、重叠、地址溢出与预算/分配失败挑战事实提取；提取后改变或释放源table，再查询owned集合。target按实际平台前提验证配置访问与无MCFG fallback，绑定Kernel artifact、compiler和topology。若fixture只模拟table改变，不宣称真实uACPI释放已经验证。改坏owned拷贝/发布检查须命中具体负证，不以任意panic替代。

## table交付背景候选（PROPOSED，具体设计见A1交付段）

### 要解决的矛盾与推荐职责

Kernel和用户态需要同一启动来源的表证据，但解释器运行状态不一定只读。推荐分开三类内容：

- 原始证据：Kernel捕获、校验并拥有普通ACPI描述表的WB副本，后期用`NO_WRITE`封印，向用户态交付只读、不可执行视图；原固件物理页不是该object的backing。
- Kernel安全事实：窄parser从确定的输入提取启动/运行期所需typed事实；PCI不长期解释uACPI表结构。保持`doc/roadmap/device-graph.md:220-230,262`同时要求snapshot和typed facts的边界，不以一者替代另一者。
- 服务工作状态：namespace、动态表及解释器可能改写的表内容由firmware_service私有拥有；不回写Kernel证据或既有boot facts。私有工作表不成为hardware authority，不能提交自己的MCFG改动要求Kernel重配置。

推荐允许服务对需要修改的表使用有界私有工作副本；最小实现优先显式复制，不为此新增Kernel COW机制。其代价是额外内存、私有表映射与预算；细节尚未独立复审或验证。若首个切片只使用sealed视图，则必须显式拒绝`TABLE_DATA`写并将其标为受限执行，不承诺完整firmware兼容，不能靠只读page fault代替可控AML错误。这里不预定所有表都要复制，首次接线根据真实解释器消费路径确认。

### 普通表也有写入路径

本地uACPI `source/interpreter.c:1246-1257`把`DataTableRegion`指向已安装表的虚拟地址，`source/default_handlers.c:286-305`允许读写，写入不经过普通OSL map broker。`tests/test-cases/table-loading-5.asl:15-23`存在通过该路径把DSDT长度改为3的测试输入。本轮直接重读源码和fixture，未运行第三方测试。因此“只有FACS可写，普通表直接只读即可运行完整uACPI”的判断撤回。

FADT初始化修改的是解释器context中的副本：`source/tables.c:1534-1576`；这不要求原始FADT证据可写。FACS的global lock及waking vector则是真实firmware共享状态，不能用服务私有副本冒充。FACS快照若用于诊断只是一份观察，不实现活同步；服务访问真实FACS须另行设计受限机制和uACPI适配，不授予整段任意可写物理内存。

### 表内地址是解析键，不是authority

保留原始RSDP、root和FADT字节及checksum，不为了搬迁改写其地址字段。交付描述项需要将原物理地址及精确长度绑定到已捕获对象区间；用户态OSL只在该集合中解析header、整表和subrange。原地址既不是当前虚拟指针，也不授权真实physical map。

输入闭包不能只包含root直接列出的表，还须涵盖实际选择的DSDT等间接引用；FACS路径独立处理。匹配应拒绝越界、溢出与有歧义重叠，不接受服务自报的新physical范围。`uacpi_table_install()`可安装虚拟表，但正常初始化及FADT处理仍会沿物理地址安装，因此仅逐张调用install并不能证明RSDP链路已替代。

对未捕获地址、未授权GAS/SystemMemory访问及动态`Load`映射，默认拒绝，绝不fallback到raw physical map。`source/interpreter.c:1479-1514`的SystemMemory `Load`可直接调用OSL map，不能只替换普通OpRegion handler就声称封住该入口。动态加载后的私有表不得倒灌为Kernel boot evidence。

### 时序与seal边界

`main.c:119-129`已初始化allocator，`:155`开始ACPI，`:163-174`建立per-CPU后初始化PCI，VT-d activation在`:197-198`。MCFG owned事实可在现PCI初始化位置准备，不必先建全表memory-object。

完整table捕获与后期sealed交付分开审：现memory-object使用依赖per-CPU的ranked lock，不能直接在当前`acpi_init()`位置调用commit/seal；Root Bundle在隔离建立后才commit/seal提供了可参考但非自动可复用的路径。早期事实若已经消费，后期不能随意重读固件并称同一输入；须保持捕获来源及内容身份，明确copy时并发固件写入和DMA的未证明范围。

`memory_object_seal_range()`只记录page seals并拒绝受管理的writable mapping，不把Kernel direct-map也变成只读，更不直接证明DMA不可写。候选需清零padding、停止发布后的Kernel别名写入、绑定隔离前提与对象生命周期，并分别验证read-only/NX、WB和DMA范围。具体对象数量、总字节预算及首次授权交付尚未确定。

### 复审处置与剩余验证

- `ACCEPTED`：snapshot与typed facts是不同职责；MCFG切片不依赖完整snapshot工程。
- `ACCEPTED`：TABLE_DATA写、动态Load直接map、FACS活状态是三个独立边界；sealed字节不自动意味着完整解释器可运行。
- `ACCEPTED`：seal约束、早晚启动时序及source identity必须分别说明，不能宣称绝对不可变或早期DMA安全。
- `DEFERRED`：ECAM非零start_bus地址公式、查表错误/缺失分类，需规范与真实捕获链证据，未定性为已证明生产缺陷。

后续单表交付证人须覆盖readonly写/PROTECT拒绝、源内存改变不改变快照、地址索引越界/重叠拒绝，以及TABLE_DATA在受限模式下明确失败或仅修改服务工作副本。工作表修改不能改变Kernel查询结果；FACS副本不能使live global-lock测试通过。完整namespace、动态Load、GAS、SCI/服务死亡须各自后续接线，不能由seal单测PASS代证。

两路独立审查均为只读，绑定Zero `c41766bd1ddbb99d0c44ff15edbe912cfb72411e`；本轮主代理复核TABLE_DATA源码/fixture、FADT间接引用及early/late锁时序。未构建或运行QEMU。外部ACPI规范提取失败（搜索/提取TLS错误，直接HTTP为403），故地址公式等规范判断仍未验证。以上是候选，不改变CONFIRMED契约或激活实现。

## 必须先红的证人

- 畸形或checksum错误table：Kernel拒绝，service不能静默回退到Kernel interpreter；
- stale provider generation：旧snapshot/旧OpRegion/旧SCI ACK被拒绝；
- 未授权SystemMemory/SystemIO/PCIConfig：明确拒绝，不靠userspace自报范围；
- service死亡、worker overflow或generation变化：SCI保持masked，不能自动rearm；
- table mapping与device MMIO使用不同cache/生命周期策略，不能复用当前“全部UC且unmap为空”的OSL路径。

## 当前结论

`ONS-007-A`的源码盘点子切片完成：真实消费者、Kernel owner、当前OSL入口和迁移阻塞点均已定位。`ONS-007-A`整体仍未完成，因为snapshot ABI、broker contract、worker/SCI terminal语义尚未建立。已授权的`ONS-007-A1`host实验不要求冻结这些契约；真实guest输入交付与库导入仍须分别确认。

## `ONS-007-A1` firmware_service最小验证计划

`firmware_service`在本切片中只是用户态模块名和职责owner，不代表完整服务已经完成。具体执行顺序及稳定ID由ones `PLAN.md`拥有：`ONS-007-A1.1`固定RSDP→XSDT/RSDT→FADT→DSDT闭包，`A1.2`建立table directory/resolver，`A1.3`复制private table object，`A1.4`接最小uACPI bootstrap，`A1.5`做边界复审。

本计划的唯一核心假设是：Kernel交付RO snapshot和受控引用元数据；userspace自行创建writable object并复制内容；`orig_base`只作table reference解析键。它不假设Kernel提供object duplicate、COW、完整snapshot ABI或FACS writable mapping。

可复核来源：

- `src/arch/x86_64/main.c:155-189`
- `src/arch/x86_64/acpi/acpi.c:436-526`
- `src/arch/x86_64/acpi/uacpi_binding.c:34-52,116-126,322-432,434-560`
- `include/arch/x86_64/acpi/acpi.h:9-51`
- `doc/roadmap/device-graph.md:215-280`

## A1 host实验与下一条真实接线

实现位置为ones `services/firmware_service/src/table_directory.py`。模型用不可变`bytes`代表RO snapshot、只读`memoryview`代表view、新建`bytearray`代表独立工作存储。它按原地址范围解析子区间，不访问真实physical memory；signature为多值索引，原地址区间和snapshot区间不得重叠。默认256 records/4 MiB只是可调host预算，不是Kernel ABI上限。

真实执行链为`build_directory → TableDirectory.resolve → discover_minimal_closure → copy_table`。实验RSDP选择XSDT或RSDT，root引用FADT，FADT通过X_DSDT或legacy DSDT解析到目录记录；DSDT不是仅凭root直列被发现。private copy可改长度字段而原证据不变，尚未由AML的DataTableRegion执行这次写入。

当前实验不证明snapshot的Kernel捕获、seal、DMA隔离、capability交付、memory object或动态table生命周期。GAS测试只验证请求kind不匹配被拒绝，不证明真实硬件broker。fixture的`AML`字节只作数据复制输入，不是可执行AML。

下一条真实库接线建议：显式使用Zero现有uACPI目录作为host实验外部输入，不复制到ones源码树、不下载，固定commit及实际source/header摘要；保持普通ones构建无此依赖。只测试`uacpi_initialize → uacpi_namespace_load`，使用合法最小AML及private table backing，未知地址统一返回`UACPI_MAP_FAILED`（`kernel_api.h:13–40`），不要返回NULL冒充映射失败。`uacpi_initialize`支持`NO_ACPI_MODE`和严格checksum flags（`uacpi.h:75–107`），但`namespace_load`仍涉及event初始化，不能据flags猜测无硬件访问。FACS、PCI/PIO和未知SystemMemory入口必须受限拒绝。

已重读现有库LICENSE：MIT，commit `9c9b26d6291a1cdd9014cc5bb6b03e596697cbfd`；FADT选择DSDT路径依据`tables.c:1553–1563`。维护者已批准仅使用该本地目录作为host实验外部输入，实际执行结果见`doc/progress.md`。没有复制或下载第三方源码，没有改变普通ones构建。

### 已跑通的受限host bootstrap

`tests/firmware_bootstrap/src/namespace.asl`经本机iasl编译为合法DSDT；实验FADT在创建时声明hardware-reduced，避免本切片未设计的SCI/FACS路径，不改写已交付snapshot。库本身保留完整模式编译，`uacpi_initialize → uacpi_namespace_load → uacpi_eval_simple_integer`真实执行。RSDP/root地址仍为原引用数值，OSL经Python resolver转为private backing指针，未知地址返回`UACPI_MAP_FAILED`。

普通表的private backing来自完整SDT复制，ctypes数组在库reset前保持存活；DataTableRegion在DSDT OEM revision字段写入`0x12345678`，snapshot仍保留初始字节。

边界：OSL依赖单线程pthread适配、试取锁和不等待的event；它们只是此fixture的host设施，不满足完整服务并发/timeout契约，不能直接迁为userspace OSL。当前`map`只区分“登记表范围/未登记范围”，不识别uACPI调用方意图；AML若把已登记表地址用作SystemMemory，仍只能触及private table backing，但这里不证明细粒度OpRegion策略。FACS及真正PIO/PCI/IRQ effect未接入，scope不能扩大。

## `ONS-007-A1`真实输入交付设计（PROPOSED）

状态：PROPOSED，当前暂停等待Zero侧`DSN-001`及snapshot/memory rights契约收拢。未确认公共契约、数值预算、ABI字段或Kernel实现。以下源码核查绑定Zero `c41766bd1ddbb99d0c44ff15edbe912cfb72411e`；本轮未构建或运行guest。host证据归`doc/progress.md`，执行顺序仍只由`PLAN.md`拥有；本段不再继续细化跨仓handoff字段。

### 先决定的矛盾

1. **证据必须来自一次受控捕获，不能启动早期读A、交付时重读B，却把两者说成同一事实。** 推荐在现有ACPI firmware handoff内、uACPI初始化前捕获，在BSP/per-CPU与隔离就绪后封装，后期不重读原固件；不能在`acpi_init()`前另开一次handoff。最终Kernel必要typed facts也须从这份捕获内容提取；第一实现探针若未迁移旧消费者，只证明新捕获链，不得宣称Kernel与service已共享canonical事实。另一条路是隔离后才捕获，省去早期存储，却无法追认旧消费者读过的内容；不推荐作为最终方案。
2. **保留root原字节与只交四种表并不总能同时满足。** 当前host root只有一个FADT，真实XSDT可有SSDT等其他引用。推荐闭包为RSDP、选定XSDT/RSDT的全部非零直接引用描述表，以及FADT实际选择的DSDT；不解析AML追动态地址，不跟随FACS/GAS。只交四种表的候选更窄，但必须承认它只是合成输入切片，不能修改root条目来伪装真实闭包。扩大捕获种类不表示Kernel解释各表语义。
3. **不能把捕获时的有效checksum称为原固件可信或全机原子快照。** 推荐定义为“有界copy得到、结构和checksum验证通过的字节集合”；发布后固定的是副本，不是固件。固件/SMM并发写、隔离前DMA、恶意但checksum合法的输入仍不获真实性证明。若要求捕获期间也有硬件一致性保证，需要另立前置条件，不能靠多读一次或checksum补出保证。

### 实际接线与推荐owner

```text
现状：EFI RSDP view -> acpi_init/uACPI -> HPET/APIC/PCI等消费者
                                -> 稍后VT-d -> Root Bundle -> init

候选：既有memory import内保存owned来源准入区间
        -> 既有firmware handoff同时准备RSDP捕获与旧ACPI context
        -> Kernel ACPI capture（早期私有存储，不发布handle）
        -> 结构/预算/checksum/闭包验证
        -> [后续迁移] Kernel窄parser提取typed facts
        -> per-CPU + 隔离前提就绪
        -> 新建RAM object、复制已捕获内容、清零padding、NO_WRITE
        -> init取得RO/NX snapshot与目录的受限访问权
        -> init依普通construction选择并启动firmware_service
        -> service自行CREATE writable object、复制表内容、尝试uACPI
           （真实非hardware-reduced输入可能在FACS访问处受限失败）
```

- Kernel ACPI capture拥有输入范围验证、原始字节、目录及捕获结果；不依赖uACPI内部table集合构建第二份authority。boot_env只提供来源与可读范围事实，不变成ACPI parser。
- Memory object拥有页、seal、mapping和引用生命周期；capture模块不能另造一套页权限机制。
- Kernel各子系统拥有从确定输入提取的typed facts；service私有表写入不能重配置这些事实。现有MCFG借用仍由`ONS-007-A-MCFG`单独关闭，不因本候选消失。
- init拥有服务选择与授权转交策略；Kernel不按字符串`firmware_service`识别特殊进程、不为它新增专用launch入口。跨进程转交的是既有RO读取权，不是object内容dup API。
- 交给init及child的authority只需覆盖RO读取、必要的受限映射与转交；不把`CAP_RIGHT_MEMORY_SEAL`或对象销毁权混入这条读取authority。注意这不是因为设计已经决定“执行必须靠seal”：Zero当前实现仍在`memory_object_validate_range_protections()`中要求`MEMORY_SEAL_EXEC_FINAL`才能映射EXEC（`src/mm/memory/memory_object.c:251-269`），但`DSN-001`已经明确把执行许可与永久不可变性解耦为待确认方向（`doc/status/current_todo.md:13-28`）。因此本候选不冻结当前耦合，也不借snapshot设计替DSN-001定案；具体RO view/right组合待该契约确认。
- 目录只索引snapshot内容；`orig_base`不是当前physical-map许可，signature不唯一。identity绑定本次捕获实例及确切内容；不得直接把当前bootstrap硬编码的`boot_generation=1`当跨boot防stale证明。

### 来源检查、闭包与预算

捕获每个地址前，先证明header及其后完整长度都位于允许读取的固件RAM区间内，检查算术溢出、物理地址可表示性与direct-map可达性；“位于direct-map窗口”不足以证明不是MMIO。header长度只是分配上界输入，copy完成后必须从副本重新核length、signature、checksum；变化则拒绝，不使用先验header解释另一个副本。

RSDP须单独处理：EFI `efi_capture_rsdp()`（`environment.c:569-597`）已将原RSDP复制到provider-owned `EfiLoaderData`页，view的`physical_start`是该handoff副本地址。它以view长度及ledger来源验证并在capture复制后重验，不走“原ACPI RAM地址”准入。RSDP入口身份明确标为handoff来源，不把该地址冒称原固件`orig_base`；root及其引用表才保留固件引用地址。若后续需要原RSDP物理身份，必须由provider显式保存，不从副本推断。

EFI当前将ACPI reclaim与NVS都折叠为`RAM + PLATFORM`（`src/arch/x86_64/boot/efi/environment.c:842-866`），而boot固件view只交RSDP（`include/boot/environment.h:36-45`）。因此“允许哪些物理区间”尚需明确provider事实，不能让capture猜测所有PLATFORM RAM均可读；也不承诺现memory分类足以作最终准入依据。这是实现前的阻断点。

完全相同的重复地址引用可解析到同一record，signature相同但不同地址保留不同record；部分重叠、长度冲突、溢出和无法完成闭包拒绝。RSDP/root选择依据现有ACPI规则，保留原字节，不为补齐闭包改地址或checksum。FACS引用可留在FADT原字节中，但没有对应可映射record；不造FACS副本假装live共享。

真实交付成功不等于真实uACPI bootstrap成功：`tables.c:324-339`会在非hardware-reduced且FACS引用非零时，于初始化阶段安装并持有FACS。没有对应record时可在此准确失败，不只是睡眠功能不可用。首个真实输入证人须分别报告capture/RO交付与解释器结果，并接受预期的受限FACS失败；不改写真实FADT伪装hardware-reduced。bootstrap成功仍仅适用于满足已验证前提的输入，FACS适配不因本设计自动激活。

预算分别覆盖record数、单表bytes、总captured bytes、page-rounded object bytes及构造临时峰值；必须在复制/分配/下一次遍历前检查，不靠最终目录拒绝止损。host的256项/4 MiB不是此契约。推荐预算固定于Kernel实验实现并在设计确认时明示；具体数值待真实OVMF/选定固件输入测量后提出，不接受由bundle或service扩大上限。超限不截断、不部分发布。

现有机制硬限制先于自定预算：`include/mm/kmalloc.h:14`上限2048 bytes，不能用一次`kmalloc(table_length)`保存普通大表；早期payload推荐buddy页式存储加小块元数据，具体分配/释放路径仍须核实。`include/mm/memory_object.h:31-55`限制64-bit object最多128页、512 KiB；单object候选必须把目录、对齐及padding一起算入上限。超过上限先明确拒绝，不顺手扩展allocator/object，也不将host 4 MiB预算移植为target承诺。

### 封装、交付与失败提交

推荐一个只读snapshot object同时承载有界目录和表bytes，减少目录/内容来自不同对象的错配。精确布局、对齐、contract identity与bootstrap定位方式留待方向确认；这不是正式schema。清零未使用字节与页尾，WB/NX，NO_WRITE seal；所有受管理映射禁止增写，生产代码停止经Kernel direct-map写该backing。seal本身不改变direct-map权限，也不构成DMA隔离证明。

推荐通过初始authority交给init，再用现有能力转交/映射机制交给子服务，而不是把它塞入外部Root Bundle（后者不是Kernel产生的firmware事实），也不复用device catalog假造资源记录。若只给init预映射地址而不给可转交的读取权，就无法直接让独立服务继续消费同一对象；精确交付必须覆盖这一跳。无需新增全局固件查询registry。

候选内部阶段为捕获准备、验证完毕、封装完成、授权发布；不是新增公共状态机。capture的seal成功不等于已交付，init首次可运行前，目录、object及读取权须全部安装成功；此前任何失败不得留下可见的半目录/半handle。初次发布成功以后源object内容不再变化。引用随mapping/capability保活，不借service地址或PID保活；服务退出只释放其引用，不能使init或其他合法读者悬空。初始capture owner在成功安装后是否保留boot-long引用，要跟typed facts是否仍借用一起审，不预设永久泄漏或自动销毁。

失败推荐：首个明确要求firmware输入的受限production lane，捕获/验证/隔离/seal/安装失败均阻止root启动，报准确阶段；不fallback到raw physical map或Kernel代跑AML。不因新切片失败悄悄改变未选择该功能的现有lane；但也不让bundle的component名称选择Kernel行为。初次root执行仍用既有`root_main_start()`作为启动提交，不新增并行提交协议。首次执行前的清理复用既有mapping/capability回滚和deferred release，不声称立即回到buddy基线。

### 当前启动时序对候选的限制

- `main.c:119-129`allocator建立；`:155-157`ACPI后立刻boot_env finalize；`:163`才建立per-CPU；`:197-204`受限VT-d production lane才完成隔离和Root Bundle import；`:230`进入production init。但未finalize不等于还能查询：`pmem_init()`已在`:120`经`boot_env_with_memory_entries()`消费memory handoff，第二次调用返回EBUSY（`src/boot/environment.c:460-490`）。来源准入事实须在既有memory import内保存为有界owned区间；不保存scope，不重开query，owner和pre-allocator存储方法须先定清。
- firmware handoff同样一次性（`environment.c:434-455`）：捕获与旧ACPI context准备必须在同一事务内，旧初始化消费明确保存的结果；不能新增capture成功消费后仍让原`acpi_init()`再查询，否则必然EBUSY并panic。该改造不要求替换SystemMemory OSL，也不自动证明旧消费者使用了捕获字节。
- `memory_object_commit()`在`src/mm/memory/memory_object.c:372-419`使用ranked lock并清零backing，不能只因allocator ready就提前调用。早期私有存储须限制在经核实可用的allocator设施；晚期封装不能重新读取原物理表。
- `root_bundle_import_isolated_source()`在`:131-164`有per-CPU、VT-d active与build guard；可参考其封装步骤，不能把Root Bundle模块改成ACPI owner。新路径首个target范围建议同样限现有隔离production lane；其他backend未证明不外推。
- 当前完整Kernel uACPI与早期消费者仍读原表；本设计不批准一次性替换全部OSL map，因该接口也服务SystemMemory。其迁移必须按table lookup与真实硬件访问分开，不让“同一个地址解析callback”倒灌成硬件broker。

### 验证入口与仍需裁定

未来证人（本轮未运行）：修改原固件输入后副本不变；header/full-copy长度不一致拒绝；MMIO或空洞地址在读之前拒绝；重复signature保留、部分重叠拒绝；root多引用与SSDT闭包完整；预算失败无部分目录；封装/映射/能力安装各点故障时root不启动；RO mapping增写及exec拒绝；init到child读取同一snapshot；child自行创建工作object后执行TABLE_DATA写，原snapshot及Kernel facts不变。mapping/cap生命周期与独立service死亡分别验，不以host bytearray或退出dump替代。

需要维护者先判断的只是前三个方向：早期单次捕获/晚期封装；保原root并捕获直接引用闭包；init转交RO读取权而非Kernel直启service。之后再明确来源准入事实、预算、交付布局与失败lane，形成Zero-owned精确候选并独立复审；当前ones文档仅承载跨仓设计讨论，不成为公开Kernel ABI权威。

外部参照尚未核实：尝试获取Linux sysfs ACPI tables ABI说明，检索403、extract/curl TLS失败；本候选不引用未取得的外部材料，也未复制外部实现。

### 首轮独立审查处置：`deleg_0103292e`

六项finding均ACCEPTED并修正候选：两项高风险为memory query已消费、firmware query会被抢占；两项中风险为RSDP实际是provider副本、allocator/object硬限制；另一项中风险为真实FACS可在bootstrap阶段阻断；低风险为RO/NX转交不得附带seal扩权。主侧已重读上述定义与调用点确认。结论仅为源码设计审查，未构建/运行；修订后的precise source-range owner、早期元数据存储及rights仍未确认，不把这次处置称实现门禁通过。
