# Show me the code --- S038.PCIe NVMe 驱动与 CLI

## 开发环境

不清楚如何搭建开发环境的朋友，请参看 S000 - 开发环境搭建：

https://www.bilibili.com/video/BV1Xm4y1V757/

## 代码仓库

github 和 gitee 双平台同步更新！

https://gitee.com/oldawei/show_me_the_code

https://github.com/oldawei/show_me_the_code

## 免责声明

切勿用于生产环境！

因使用不当造成的任何损失，本文作者概不担责！

本项目中的代码，只做学习使用，没有经过严格测试，不保证结果的准确性可靠性！

## NVMe 驱动

本实例在 qemu `riscv32 virt` 平台上实现了对 PCIe NVMe 控制器（`-device nvme`
，PCI ID `1b36:0010`）的驱动：

- PCIe 探测/BAR 分配复用 `source/driver/pcie/pci.c`（ECAM 配置空间、64 位 BAR、MSI-X）；
- NVMe 控制器初始化：复位、读取 CAP/VS、配置 AQA/ASQ/ACQ、CC.EN 使能、
  等待 CSTS.RDY、Identify Controller / Namespace、创建 I/O CQ/SQ（队列深度 16）；
- 管理命令：Identify、Get Log Page、Get/Set Features、通用 admin passthrough；
- I/O 命令：Read、Write、Flush（512B/4K LBA，支持多块连续读写，PRP1/PRP2 跨页）；
- 完成队列轮询回收，MSI-X 向量已使能并注册中断处理函数（可用于统计中断）；
- 支持正常关机（CC.SHN）与重新初始化（`reset` 命令）。

## 启动自检测试（进入 CLI 之前）

`main()` 在 `nvme_init()` 成功后、`cli_init()` 之前调用 `nvme_selftest()`
（实现见 `source/nvme/nvme_test.c`），全部测试通过后才打印 `nvme cli ready`
并进入命令行；若任一测试失败则打印失败项并停在 `while(1)`，不启动 CLI
（自检期间串口输入会被丢弃，`cli_tick()` 在 `cli_init()` 前处于未就绪状态）。

自检覆盖内容：

| 测试项 | 说明 |
|---|---|
| identity | 校验 LBA 大小（2 的幂且 ≤ 4096）、命名空间容量 ≥ 64 块、Identify 数据非空 |
| single-block rw | LBA 0 写 1 块再读回，逐字节比对递增 pattern |
| 2-page rw + PRP | 8 KiB 写/读（16×512B），检查 PRP1=缓冲地址，PRP2 直接等于第二个 4 KiB 页（非 PRP 列表） |
| 4-page rw + PRP list | 16 KiB 写/读（32×512B），检查 PRP2 指向页对齐的 PRP 列表，且列表各项依次为 `PRP1 + n*4096` |
| single-page PRP | 单页传输时 PRP2 必须为 0（由 `nvme_fill_prp()` 记录到 `g_nvme.prp_last_*` 供检查） |
| SGL | 要求控制器 Identify SGLS bit0 置位（QEMU 为 1，不支持时打印 skipped）；依次测试：single 模式（8 KiB，SQE 的 PSDT=SGL、SGL1 为单个 Data Block 描述符覆盖整段）、segment 模式（16 KiB，SGL1 为 Last Segment 指向页对齐段页，段页内每 4 KiB 一个 Data Block 描述符）写读往返并校验数据及 SGL 描述符内容；最后恢复 PRP 模式 |
| queue wrap | 连续 98 条命令（> 队列深度 16 的三倍），验证 I/O SQ/CQ 回绕和 phase tag 翻转后数据仍正确 |
| flush | 提交 Flush 命令并检查成功 |
| write-zeroes / dsm | 控制器 ONCS bit3/bit2 不支持时打印 skipped；Write Zeroes 写入 4 块后清零中间 2 块，校验被清零块读回为零、范围外前后块数据不变，并测试 DEAC=1 变体及非法参数；DSM/deallocate 写入 4 块后以 2 个 range 下发 deallocate（AD=1），校验相邻未被释放的块数据不变（规范中 deallocate 为建议性操作，后端可能保留旧数据或返回零，不强制要求清零），再测试单块 `nvme_deallocate()` 封装及非法参数 |
| msix | 检查 MSI-X 配置与投递：Admin 队列使用 vector 0（IRQ 128），I/O 队列使用 vector 1（IRQ 129），两个中断号不同；两个 table 项都指向 IMSIC（`0x24000000`）且未屏蔽，`msg_data` 分别等于各自的 IRQ；提交 Admin 命令（Identify）只使 `admin_irq_count` 递增、提交 I/O 命令（Flush）只使 `io_irq_count` 递增，互不串扰 |
| negative checks | NULL 缓冲、非页对齐缓冲、nlb=0、越界 LBA 必须被驱动拒绝（不触碰设备）；按 MDTS 计算最大传输大小（`2^MDTS × (4096 << CAP.MPSMIN)`，MDTS=0 无限制）并检查超过 MDTS 的请求被拒绝、边界值可通过 |
| lba format / 4K LBA | 通过 Format NVM 在 512 与 4096 字节 LBA 之间切换（双向）；每次切换后重新 Identify 并校验缓存 LBA 大小与 `lbads`；执行单块读写（4K 时校验单块正好 1 页、PRP2 清零）、2 页多块读写（4K 时 2 块，校验 PRP2 指向第二页）、命名空间最后一块读写，以及越界 LBA 拒绝；最后恢复原始 LBA 格式 |

QEMU 实测输出示例（位于 `nvme: controller ready` 之后）：

```
nvme-selftest: starting
nvme-selftest: identity ok (1b36:1af4, 32768 LBAs x 512 B)
nvme-selftest: single-block rw ok (lba 0, 512 bytes)
nvme-selftest: 2-page rw ok (16 LBAs = 8192 bytes, prp2 0x8010c000)
nvme-selftest: 4-page rw ok (32 LBAs = 16384 bytes, prp2 list 0x80104000)
nvme-selftest: prp usage ok (1 page -> prp2 clear, 2 pages -> prp2=page2, >2 pages -> prp list)
nvme-selftest: sgl single rw ok (8192 bytes, 1 data block desc)
nvme-selftest: sgl segment rw ok (16384 bytes, 4 segment descs)
nvme-selftest: sgl usage ok (single -> SGL1 data block, segment -> last segment + per-page data blocks)
nvme-selftest: queue wrap ok (98 commands > depth 16)
nvme-selftest: flush ok
nvme-selftest: write-zeroes ok (4 blocks, deac variant, bounds checked)
nvme-selftest: dsm/deallocate ok (2 ranges + 1-block wrapper, backend kept data (advisory), bounds checked)
nvme-selftest: msix config ok (pos 0x20040 admin irq 128, io irq 129, table 0x40002000 -> imsic 0x24000000)
nvme-selftest: adminq irq ok (irq 128, admin count 5 -> 6)
nvme-selftest: ioq irq ok (irq 129, io count 107 -> 108)
nvme-selftest: 4096-byte LBA rw ok (4096 blocks)
nvme-selftest: 512-byte LBA rw ok (32768 blocks)
nvme-selftest: lba format switch ok (512 <-> 4096, restored 512)
nvme-selftest: mdts check ok (mdts=7 max transfer 524288 bytes)
nvme-selftest: negative checks ok
nvme-selftest: all tests passed

nvme cli ready, type 'help' for commands
nvme>
```

MSI-X 说明：

- 驱动在 `nvme_probe()` 中调用 `pci_set_msix()`，请求 2 个 vector：vector 0 分配给
  Admin 队列（`nvme_admin_irq_handler`，IRQ 128），vector 1 分配给 I/O 队列
  （`nvme_io_irq_handler`，IRQ 129）；两个 table 项都指向 M-mode IMSIC
  （`0x24000000`），`msg_data` 分别为 128 和 129；
- Admin CQ 使用默认 vector 0，I/O CQ 在 Create I/O Completion Queue 中设置 `IV=1`；
- 完成队列仍由主机轮询回收，中断处理函数只负责分别计数（`admin_irq_count` /
  `io_irq_count`，总计数 `irq_count`）；
- 自检要求 `use_msix` 为 1 且分配了两个不同中断号，否则报错；任何 vector 配置错误
  或 adminq/ioq 完成未触发对应中断、或串到另一个 vector，都会使自检失败并阻止进入 CLI；
- `nvme_shutdown()` 关闭 MSI-X 后，再次 `nvme_init()`（CLI `reset` 或重新初始化）
  会重新调用 `nvme_msix_setup()` 并按原 IRQ 号恢复两个向量，`reset` 后
  `caps`/`show-regs` 可见 `admin_irq=128 io_irq=129`。

PRP 规则说明（NVMe 规范）：传输不超过 4 KiB 时只用 PRP1；跨 2 页时 PRP2 直接
指向第二页；跨 3 页及以上时 PRP2 指向 PRP 列表页，列表第 0 项为第三页地址。

4K LBA 支持说明：

- 驱动不再假定 512 字节扇区：`nvme_cache_ns()` 按 Identify Namespace 的 `flbas`
  选中 LBA Format，`lbads` 换算为 `lba_size`（支持 512/1K/2K/4K；`lbads` 不在
  9..12 时回退 512 并打印提示），同时记录可用格式位图 `lbaf_cap`（bit0=512，bit1=4096）；
- `nvme_read()` / `nvme_write()` 按 `lba_size` 计算字节数并对 32 位长度做溢出保护；
- CLI 的 `read`/`write` 块数上限按当前 LBA 大小动态计算（64 KiB / `lba_size`），
  在 4K LBA 下最多 16 块，不会越界 `gs_io_buf`；
- 新增 Admin 命令 `nvme_format_nvm()`（Format NVM，opcode 0x80）与 CLI 命令
  `format <lba_size> [ses]`：按目标字节数找到对应 `lbaf`（`nvme_lbaf_for_size()`），
  下发 Format NVM，成功后重新 Identify 刷新 `lba_size`/`lbads`/`nsze`，随后
  `read`/`write` 立即按新 LBA 大小工作；
- QEMU 实测：默认设备（512B LBA）可在自检和 CLI 中切换到 4096B 并切回；以
  `logical_block_size=4096,physical_block_size=4096` 启动时自检同样通过（4096 块 × 4 KiB）。

QEMU 以 4K LBA 启动示例：

```sh
make qemu LBA4K=1          # 或在 run_test.sh 中设置 LBA4K=1
LBA4K=1 ./run_test.sh tests/cmd.txt 30
```

等价于给 `-device nvme,...` 追加 `,logical_block_size=4096,physical_block_size=4096`。
CLI 中可随时用 `format 4096` / `format 512` 切换当前命名空间的 LBA 格式（会擦除数据）。

SGL 支持说明（I/O 队列）：

- 控制器在 Identify Controller 的 SGLS 字段声明 SGL 能力（QEMU 9.2.4 的值为
  `0x00080001`）：bits1:0 = NVM 命令集 SGL 档位（00b 不支持 / 01b 支持且无对齐
  要求 / 10b 支持且要求 dword 对齐 / 11b 保留），bit2 = Keyed SGL Data Block
  描述符，bit16 = SGL Bit Bucket 描述符，bit17 = 字节对齐元数据缓冲，bit18 = SGL
  长度可大于传输数据量，bit19 = MPTR 指向单 qword 对齐描述符的 SGL 段，bit20 =
  SGL 描述符 Address 字段可带偏移，bit21 = Transport SGL Data Block 描述符；驱动
  缓存为 `g_nvme.sgls`，提供 `nvme_sgl_supported()` / `nvme_sgl_nvm_mode()` /
  `nvme_sgl_keyed_supported()` / `nvme_sgl_bitbucket_supported()` 查询，并在
  `caps`、`id-ctrl` 和 `sgl` 命令中输出各字段及 Bit Bucket 支持情况（QEMU 9.2.4
  中 `0x00080001` = bits1:0 `01b` + bit19 `MPTR SGL`，bit16=0 即 Bit Bucket 不支持：
  `BitBucket: 0` / `bitbucket=0`）；
- I/O 数据路径（`nvme_read`/`nvme_write`/`nvme_io_passthrough`）通过
  `nvme_fill_io_data()` 选择 PRP 或 SGL：SGL 模式下 SQE byte1 的 PSDT（bits 7:6）
  置为 01b，16 字节 SGL1 描述符与 prp1/prp2 字段重叠（描述符格式：addr 8B、len 4B、
  rsvd 3B、type 1B，其中 type 的高 4 位为描述符类型、低 4 位为子类型）；
- 支持两种 SGL 模式（`g_nvme.sgl_mode`，可用 CLI `sgl` 命令切换）：
  - `single`：SGL1 直接是 Data Block 描述符（type 0x0），覆盖整个传输缓冲；
  - `segment`：SGL1 是 Last Segment 描述符（type 0x3）指向一个 4 KiB 对齐的段页，
    段页内每 4 KiB 一个 Data Block 描述符，最后一项按剩余长度填写；
- 最近一次 SGL 配置记录在 `g_nvme.sgl_last_*`（地址/长度/描述符数/段页地址/
  段页长度及前 8 个描述符项），供自检检查；`last_psdt` 记录最后一次 I/O SQE 的
  PSDT 位。

若未插入 `-device nvme`，`nvme_init()` 返回 `NVME_E_NO_DEV(-3)`，跳过自检，
仍进入 CLI 以便查看 `list` 等命令提示 "No NVMe devices found"。

## CLI 接口

基于 UART 接收中断 + 定时器节拍的字符型命令行（`source/cli/cli.c`），
NVMe 具体命令在 `source/nvme/nvme_cli.c` 中注册。支持命令名补全前缀匹配和 `help`：

| 命令 | 说明 |
|---|---|
| `help [cmd]` | 列出/查看命令帮助 |
| `list` | 列出 NVMe 控制器和命名空间（类似 nvme-cli `list`） |
| `id-ctrl` | Identify Controller，打印 vid/ssvid/sn/mn/fr/mdts 等字段 |
| `id-ns [nsid]` | Identify Namespace，打印 nsze/ncap/nuse 和 LBA Format 列表 |
| `list-ns` | 扫描并列出活动的命名空间 |
| `caps` | 打印 NVMe 设备支持的能力集（CAP/CC/CSTS 寄存器、Identify 能力字段、支持的 Admin/IO 命令） |
| `show-regs` | 读取并解码控制器寄存器（CAP/VS/CC/CSTS/AQA/ASQ/ACQ 等） |
| `get-feature <fid> [sel]` | Get Features，例如 `get-feature 7` 读取队列数 |
| `set-feature <fid> <val>` | Set Features，例如 `set-feature 4 0x100` 设置温度阈值 |
| `get-log <id> [numd] [nsid]` | Get Log Page 并转储十六进制 |
| `smart-log` | SMART / Health 日志（温度、数据单元、上电时间等） |
| `error-log [n]` | 错误日志 |
| `read <lba> [nlb]` | 读取逻辑块（LBA 以当前 LBA 大小为单位，最多 64KiB/lba_size 块） |
| `write <lba> [nlb] [pattern]` | 写入逻辑块，数据为 pattern+i 的递增字节 |
| `flush [nsid]` | Flush 命令 |
| `write-zeroes <lba> [nlb] [deac]` | Write Zeroes（0x08）将指定范围清零，deac=1 时请求同时释放（DEAC）；需控制器 ONCS bit3 支持 |
| `dsm <lba> <nlb> [idr] [idw] [ad]` | Dataset Management（0x09）：对指定范围下发 DSM 属性（默认 AD=1 即 deallocate）；需 ONCS bit2 支持（范围项中 Length in logical blocks 按 NVMe 1.4c Figure 370 为 1-based） |
| `sgl [off\|single\|segment]` | 查看或切换 I/O 队列数据指针模式：PRP 或 SGL（不支持 SGL 时提示失败） |
| `format <lba_size> [ses]` | Format NVM 切换命名空间 LBA 格式（512/4096 等，需命名空间支持） |
| `admin-passthru <op> [nsid] [cdw10..15] [data_len]` | 通用 Admin 命令 |
| `io-passthru <op> <nsid> <lba> [nlb] [data_len]` | 通用 NVM I/O 命令 |
| `reset` | 正常关机后重新初始化控制器 |
| `selftest [nsid]` | 启动设备自检 |

## 能力集输出：`caps` 与启动时自动打印

控制器初始化完成后（`nvme: controller ready` 之后、自检测试之前）会自动打印一次
能力集；进入 CLI 后也可以随时执行 `caps` 重新打印。实现位于
`source/nvme/nvme_caps.c` 的 `nvme_show_caps()`。

### 打印内容

1. **PCI / 版本 / MSI-X 状态**
   - PCI 设备 ID 和 ECAM 地址、BAR0 地址、MSI-X 是否使能及 IRQ base
   - VS 寄存器解码为 `主版本.次版本.修订`，如 `0x00010400` → `1.4.0`

2. **CAP（Controller Capabilities，64 位）寄存器逐字段解码（NVMe 1.4c Figure 69）**
   - `MQES`：最大队列深度（0-based）
   - `CQR`：是否要求连续队列
   - `TO`：超时值（500ms 单位）
   - `DSTRD`：doorbell 步长（`4 << DSTRD` 字节）
   - `NSSRS`：是否支持 NVM Subsystem Reset
   - `CSS`：bits44:37 Command Sets Supported（bit37 NVM command set，bits38:43 保留，
     bit44 置 1 表示不支持任何 I/O Command Set / 仅 Admin）
   - `BPS`：Boot Partition Skip（bit45）
   - `MPSMIN`（bits51:48）/ `MPSMAX`（bits55:52）：最小/最大内存页大小
   - `PMRS`（bit56）/ `CMBS`（bit57）：持久内存区 / Controller Memory Buffer 支持

3. **CC（Controller Configuration）与 CSTS（Controller Status）寄存器**
   - CC：`EN`、`CSS`、`MPS`、`AMS`、`SHN`、`IOSQES`/`IOCQES`
   - CSTS：`RDY`、`CFS`、`SHST`

4. **Identify Controller 能力字段**
   - `VID/SSVID`、型号、固件版本
   - `MDTS`（最大传输大小，字节数 = `2^MDTS × (4096 << CAP.MPSMIN)`；`MDTS=0` 表示无限制）
   - `SQES`/`CQES`（队列项最小/最大字节数）
   - `NN`（命名空间数）、`MAXCMD`
   - `VWC`：bit0 易失写缓存存在；bits2:1 表示 Flush 对 NSID=FFFFFFFFh 的行为
     （10b 不支持、11b 支持）
   - `AWUN`/`AWUPF`：原子写单元（0-based，实际 LBA 数 = 值 + 1）
   - `ONCS`（可选 NVM 命令支持，NVMe 1.4c 字节 521:520）：bit0 Compare、bit1 Write
     Uncorrectable、bit2 Dataset Management、bit3 Write Zeroes、bit4 Save 字段/Select
     字段可非零、bit5 Reservations、bit6 Timestamp、bit7 Verify，bits15:8 保留
     （若置位单独标为 `ONCS rsvd`）
   - `FUSES`：bit0 Compare and Write 融合操作
   - `FNA`（Format NVM Attributes）：bit0 format（不含 secure erase）作用于所有命名空间、
     bit1 secure erase 作用于所有命名空间、bit2 支持 cryptographic erase
   - `OACS`（字节 257:256）：bit0 Security Send/Receive、bit1 Format NVM、
     bit2 Firmware Commit/Image Download、bit3 Namespace Management、
     bit4 Device Self-test、bit5 Directives、bit6 NVMe-MI、bit7 Virtualization
     Management、bit8 Doorbell Buffer Config、bit9 Get LBA Status（bits15:10 保留）
   - `LPA`（字节 261）：bit0 SMART/Health per namespace、bit1 Commands Supported &
     Effects log、bit2 Extended data、bit3 Telemetry、bit4 Persistent Event Log
     （bits7:5 保留）
   - `ELPE`、`FRMW`

5. **当前命名空间几何参数**
   - `NSZE`/`NCAP`/`NUSE`、LBA 大小、当前 LBA Format 索引

6. **控制器实际支持的命令列表**
   - 读取 Commands Supported and Effects 日志页（LID 0x05，完整 4096 字节），
     逐条列出 Admin 命令和 I/O 命令的 opcode、名称，以及 `[LBCC]`（逻辑块内容
     变更）、`[NCC]`（命名空间能力变更）、`[NIC]`（命名空间清单变更）、
     `[CCC]`（控制器能力变更）、`[CSE]`（提交/执行限制）标志

### 实测输出示例（QEMU 9.2.4 `-device nvme`）

```
================ NVMe capabilities ================
PCI      : 1b36:1af4 at 0x00020000, BAR0 0x40000000, MSI-X enabled (irq base 128)
VS       : 0x00010400 (1.4.0)
CAP register: 0x004018200f0107ff
  MQES    : 2048 (max queue entries, 0-based=2047)
  CQR     : 1 (contiguous queues required)
  TO      : 15 (7500 ms, 500ms units)
  DSTRD   : 0 (doorbell stride 4 bytes)
  NSSRS   : 0 (not supported)
  CSS     : 0xc1 (NVM, no I/O command set (admin only), reserved bits 0x40 set)
  BPS     : 0 (no boot partition skip)
  MPSMIN  : 0 (min page 4096 bytes)
  MPSMAX  : 4 (max page 65536 bytes)
  PMRS    : 0 (no PMR)
  CMBS    : 0 (no CMB)
CC register: 0x00460001
  EN      : 1 (enabled)
  CSS     : 0 (NVM command set)
  MPS     : 0 (memory page 4096 bytes)
  AMS     : 0 (round robin)
  SHN     : 0 (no shutdown)
  IOSQES  : 6 (submission queue entry 64 bytes)
  IOCQES  : 4 (completion queue entry 16 bytes)
CSTS register: 0x00000001
  RDY     : 1 (ready)
  CFS     : 0 (ok)
  SHST    : 0 (no shutdown)
Identify Controller capabilities:
  VID/SSVID : 0x1b36/0x1af4  model "QEMU NVMe Ctrl ..."  fw "9.2.4"
  MDTS      : 7 (max transfer 524288 bytes)
  SQES/CQES : 0x66/0x44 (SQ min 64 max 64, CQ min 16 max 16 bytes)
  NN        : 256 namespaces
  MAXCMD    : 0
  VWC       : 0x07 (volatile write cache present; Flush NSID FFFFFFFFh=supported)
  AWUN/AWUPF: 0/0 (0-based atomic write unit, 1/1 LBAs)
  ONCS      : 0x0000005d (Compare, Dataset Management, Write Zeroes, Save/Select field non-zero, Timestamp)
  ONCS rsvd : 0x0700 (reserved bits set)
  FUSES     : 0x0000  Compare+Write fused: not supported
  FNA       : 0x00  format=per namespace, secure-erase=per namespace, crypto-erase=not supported
  OACS      : 0x0000012a (Format NVM, Namespace Management, Directives, Doorbell Buffer Config)
  LPA       : 0x00000007 (SMART/Health per namespace, Commands Supported & Effects log, Extended data for Get Log Page)
  ELPE: 0  FRMW: 0x03 (slots=1, slot1_ro=1, no_reset=0)
Namespace 1 capabilities:
  NSZE/NCAP/NUSE : 32768 / 32768 / 32768 blocks
  LBA size       : 512 bytes (lbaf 0, lbads 9, flbas 0x00, nlbaf 7)
Supported Admin commands (log 0x05):
  0x00 Delete I/O Submission Queue
  0x01 Create I/O Submission Queue
  0x02 Get Log Page
  ...
  0x06 Identify
  0x09 Set Features
  0x0a Get Features
  ...
  0x80 Format NVM                       [LBCC]
Supported I/O commands (log 0x05):
  0x00 Flush                            [LBCC]
  0x01 Write                            [LBCC]
  0x02 Read
  0x04 Write Uncorrectable
  0x05 Compare
  0x08 Write Zeroes                     [LBCC]
  0x09 Dataset Management               [LBCC]
  0x0c Verify
===================================================
```

说明：Commands Supported and Effects 日志页不可用时（例如设备不支持 LPA bit1
或 LID 0x05），`caps` 会打印 `Commands Supported & Effects log (0x05): unavailable`
并继续输出其余能力信息。

## CLI 命令详解：get-feature / set-feature / get-log

### 1. `get-feature <fid> [sel]`

读取控制器特性（NVMe Admin 命令 Get Features，opcode 0x0A）。对应 nvme-cli 的
`nvme get-feature`。

**参数**

| 参数 | 说明 |
|---|---|
| `fid` | Feature Identifier，十进制或 `0x` 十六进制，范围 0x00~0xFF，对应 CDW10[7:0] |
| `sel` | 可选，Select 字段（0=当前值，1=默认值，2=已保存值，3=支持值），对应 CDW10[10:8]，默认 0 |

**输出**

- 成功：`get-feature: fid 0x07 = 0x003f003f`，值为 32 位（命令完成队列 DW0 的 result 字段）
- 当 `fid=0x07`（Number of Queues）时额外解码：高 16 位为最大完成队列数（NCQR），
  低 16 位为最大提交队列数（NSQR），均为 0-based，实际数量要 +1
- 失败：`get-feature: failed rc=<驱动返回码> status=0x<完成状态> (<状态字符串>)`

**示例（QEMU NVMe 实测）**

```
nvme> get-feature 7
get-feature: fid 0x07 = 0x003f003f
  ncqr 63 nsqr 63
nvme> get-feature 0x07 1
get-feature: fid 0x07 = 0x003f003f
  ncqr 63 nsqr 63
nvme> get-feature 0x08
get-feature: fid 0x08 = 0x00000000
nvme> get-feature 0x04
get-feature: fid 0x04 = 0x00000157
```

**常用 FID 值**

| FID | 名称 | 说明 |
|---|---|---|
| 0x01 | Arbitration | 仲裁机制 |
| 0x02 | Power Management | 电源管理 |
| 0x04 | Temperature Threshold | 温度阈值（如 0x157 = 343 K） |
| 0x05 | Error Recovery | 错误恢复 |
| 0x07 | Number of Queues | 队列数（本驱动会解码 NCQR/NSQR） |
| 0x08 | Interrupt Coalescing | 中断合并 |
| 0x09 | Interrupt Vector Configuration | 中断向量配置 |
| 0x0B | Asynchronous Event Configuration | 异步事件配置 |

### 2. `set-feature <fid> <value>`

设置控制器特性（NVMe Admin 命令 Set Features，opcode 0x09）。对应 nvme-cli 的
`nvme set-feature`。

**参数**

| 参数 | 说明 |
|---|---|
| `fid` | Feature Identifier，0x00~0xFF，对应 CDW10[7:0] |
| `value` | 特性的 32 位参数值，直接写入 CDW11（十进制或 `0x` 十六进制） |

**输出**

- 成功：`set-feature: fid 0x04 = 0x0000012c`（回显写入的 value）
- 失败：`set-feature: failed rc=<返回码> status=0x<完成状态> (<状态字符串>)`

**示例（QEMU NVMe 实测）**

```
nvme> set-feature 0x04 0x12c
set-feature: fid 0x04 = 0x0000012c
nvme> get-feature 0x04
get-feature: fid 0x04 = 0x0000012c
nvme> set-feature 0x07 0x00030003
set-feature: failed rc=-5 status=0x8019 (COMMAND_SEQUENCE_ERROR)
```

说明：QEMU 中 Temperature Threshold（fid 0x04）可读写，设置后可立即用
`get-feature 0x04` 读到新值；而 Number of Queues（fid 0x07）在 I/O 队列创建之后
再修改会返回 `COMMAND_SEQUENCE_ERROR`，这是规范要求的行为，并非驱动错误。

**注意**：value 直接对应 CDW11，部分特性需要把多个字段打包进这一个 32 位值
（例如 Interrupt Coalescing 的 THR 在低 8 位、TIME 在高 8 位）。

### 3. `get-log <log_id> [numd] [nsid]`

读取日志页（NVMe Admin 命令 Get Log Page，opcode 0x02），十六进制转储。对应
nvme-cli 的 `nvme get-log`。

**参数**

| 参数 | 说明 | 默认值 |
|---|---|---|
| `log_id` | 日志页 ID（LID），0x00~0xFF | 必填 |
| `numd` | 读取的 DWORD 数减 1（0-based）；实际字节数 = `(numd + 1) * 4`，最大 1023（即 4096 字节，受 CLI 缓冲限制） | 127（512 字节） |
| `nsid` | 命名空间 ID，控制器级日志填 `0xffffffff` | `0xffffffff` |

**输出**：每行 16 字节的十六进制转储，行首为偏移；若命令失败打印
`get-log: failed rc=<返回码> status=0x<完成状态> (<状态字符串>)`。

**示例（QEMU NVMe 实测）**

```
nvme> get-log 1 15
0000: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
...
0030: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
nvme> get-log 2 63
0000: 02 43 01 00 00 00 00 00 00 00 00 00 00 00 00 00
0010: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
...
00f0: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
nvme> get-log 3 15
0000: 01 00 00 00 00 00 00 00 31 2e 30 20 20 20 20 20
0010: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
...
0030: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
nvme> get-log 5 15
0000: 01 00 00 00 01 00 00 00 01 00 00 00 00 00 00 00
...
0030: 01 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
nvme> get-log 0x99 15
get-log: failed rc=-5 status=0x8004 (INVALID_FIELD)
```

**常用 LID 值**

| LID | 名称 | 建议 numd | 说明 |
|---|---|---|---|
| 0x01 | Error Information | 15（64 字节） | 错误日志；也可用 `error-log` 命令 |
| 0x02 | SMART / Health Information | 127（512 字节） | 温度、数据单元等；也可用 `smart-log` 命令（解码输出） |
| 0x03 | Firmware Slot Information | 127 | 当前激活固件槽与版本（示例中 `31 2e 30` 即 "1.0"） |
| 0x05 | Commands Supported and Effects | 1023（最大 4096） | 本命令的缓冲最大 1024 字节，`numd` 会被截断到 255 |
| 0x06 | Device Self-test | 不可用时返回 `INVALID_FIELD` | 需要控制器支持 |
| 0x99（未定义） | - | - | 返回 `INVALID_FIELD` |

**错误码说明**

| status 字段 | 含义 | 常见原因 |
|---|---|---|
| `0x8003` | INVALID_OPCODE | 不存在的 Admin opcode |
| `0x8004` / `0x8005` | INVALID_FIELD | 不支持的 log_id（如 0x00、未定义 LID），或参数超范围 |
| `0x8019` | COMMAND_SEQUENCE_ERROR | 当前状态下不允许该 Set Features（如已建队列后改 fid 0x07） |

`rc=-5` 为驱动错误码 `NVME_E_STATUS`，表示命令已发出但设备返回了非零状态字段；
状态字段解释见 `nvme_status_str()`。

## 演示

1. cd code/s038/

2. make

3. make qemu

4. 在串口输入命令，例如：

```
help
list
id-ctrl
id-ns
show-regs
smart-log
write 0 2 0x5a
read 0 2
flush
reset
```

退出 qemu: **Ctrl** + **a** + **x**

也可以使用脚本自动运行并保存日志：

```sh
./run_test.sh tests/cmd.txt 30
```

## 目录结构

```
source/nvme/nvme.h       NVMe 寄存器/数据结构/驱动接口定义
source/nvme/nvme.c       NVMe 控制器驱动
source/nvme/nvme_cli.c   NVMe CLI 命令实现
source/cli/cli.c         命令行解释器
source/driver/pcie/      PCIe ECAM/BAR/MSI-X 驱动（复用 s025）
source/platform/         APLIC/IMSIC/ACLINT/RISC-V virt 平台代码
```

## 主页

更多信息，请关注B站 **芯片人阿伟**：

https://space.bilibili.com/243180540