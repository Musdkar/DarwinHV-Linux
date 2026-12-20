# 07 — Route 2 架构性能瓶颈定量剖析与突破性演进路线评估

**日期**: 2026-12-20  
**目标硬件**: macOS 26.7.2 (`25G332`, `x86_64`), AMD Ryzen 7 9800X3D (Zen 5, 8C/16T, `4.70 GHz` Invariant TSC, 96 MiB 3D V-Cache), 48 GiB RAM, AMD Radeon RX 6900 XT (`amdgpu_gfx1030`, 16 GiB GDDR6 VRAM, Metal 3 + MetalFX Spatial), `AMDHV.kext` v0.7.1, 200 Hz 显示器 (`5.0 ms` 刷新周期)  
**分析对象**: Route 2 执行栈 (`src/amdhv-run/` + `liblkd` + `wsd` + Linux `voile-wine` 11.0 + Neptune + `libdxmt-native.dylib`) 运行 VRChat (Unity IL2CPP D3D11 + Epic Online Services Linux Easy Anti-Cheat)  
**数据来源**: `build/perf/` (`home-comparison.txt`, `after.sample`, `host.sample`, `renderer.sample`, `wineserver.sample`, `paired.log`, `after-home/{guest,wsd,neptune}.log`, `before-close/{guest,wsd}.log`, `baseline/`), `build/vrchat-logs/{wsd,neptune}.log`, `VRChat.exe_dxmt.log`, `docs/01`–`06`, 及全部引擎/LKD/Neptune/DXMT 源码。所有日志中均已确认无账号、Token 或房间 ID 泄露。

---

## 执行摘要与核心结论

1. **当前 60–69 FPS 的根本瓶颈不在 GPU/Metal/DXMT，也不在纯计算指令吞吐，而在“AMDHV 高昂的边界穿越成本 × Unity/Wine 极高频率的同步与时钟系统调用（14.54 万次/秒）× 16-vCPU 池化线程切换税”叠加在 Unity 主线程单核关键路径上。**
   - 在 VRChat Home 实测中（MetalFX Spatial 75%，`1025×768 → 1367×1024`，单玩家），Neptune 提交帧率为 **68.87 FPS（`14.520 ms/帧`）**，`wsd` 显示帧率为 **60.37 FPS（`16.564 ms/帧`，剔除 macOS 窗口遮挡后 68 组为 `14.432 ms` / `69.3 FPS`）**，GPU 端 MetalFX Spatial 仅耗 **`0.16 ms`**，DXMT 编码工作线程在采样中仅占 **单核的 4.0%**，Neptune GPU fence 等待仅 **`2.28–2.69 ms`**。
   - 反观 Guest 侧，`VRChat.exe` (`pid=28160`) 完全受限于**单核主线程 `T_293862`**（在 `954` 次采样、2 ms/采样 ≈ `1.91 s` 的采样窗口中，`818` 采样处于 `RunSlice`、`28` 采样自旋、`88` 采样等待 `futex`——**有效单核占用高达 98%**）及其与 **15 个 Unity Job Worker (`T_293918..T_293933`)** 之间每秒 **73,204 次 `futex`** 与 **60,273 次 `clock_gettime`** 的高频边界穿越。
2. **x86-64 AMDHV 与 Apple Silicon FEXCore 的性能物理特性完全倒置。**
   - `voile-lkd` 原先面向 Apple Silicon + FEXCore 设计：FEX 的痛点是 x86→ARM64 JIT 翻译开销，但每次 `SYSCALL` 只是进程内普通函数调用（`clock_gettime` 仅 **`150 ns`**，`NtYieldExecution` 三次调用合计 **`1.6 µs`**，见 `upstream/voile-lkd/docs/journal/02-performance.md`）。
   - 在我们的 x86-64 `AMDHV` 上，纯 Ring-3 计算几乎 **0% 开销（原生 Zen 5 满速）**，但每次 `SYSCALL` 都必须穿越硬件 AMD-V VM-Exit + XNU `_hv_vcpu_run` + `AMDHV` 2,440 B XSAVE 保存/恢复：内联 `clock_gettime` 高达 **`3,383 ns`（比 FEX 慢 22.5×，比原生 vDSO 慢 ~200×）**；非内联 `futex_miss` 高达 **`12,655 ns`**；`futex` 双线程乒乓高达 **`22,793 ns`**。原封不动沿用 FEX 时代的无 vDSO、管道唤醒私有 `futex`、全量 `XCR0/DR` 刷写和池化线程移交，直接把大量 CPU 消耗在了边界上。
3. **定量预算表明：当前 Route 2 的虚拟化/模拟层吃掉了全进程约 45%–48% 的活跃 CPU（约 `1.43–1.49` 核），以及 Unity 主线程单帧 `14.52 ms` 中的约 `4.5–6.5 ms`（~31%–45%）。**
   - 扣除这些边界损耗后，Unity IL2CPP + Wine 在 9800X3D 上的真实主线程计算底噪约为 **`7.0–9.0 ms/帧`**（对应 **110–145 FPS** 的单核天花板，与 `after-home/guest.log` 中观测到的最佳 10 组 `7.184 ms / 139.2 FPS` 吻合）。
4. **四大架构路线总判：**
   - **主推路线 — Path A（Route 2 分层架构跃迁）**：在不破坏任何 Linux EAC 契约（已实测通过 `301`）的前提下：
     - **Tier A1（短期即刻收益，纯工程优化）**：Ring-3 vDSO + LKD 私有 `futex` 改 `os_sync_wait_on_address` + 消除 `XCR0/DR` 与 `PoolEvent` 自旋 + 扩大内联 + 放宽 `NPT_MAX_FRAME_LATENCY=2` 与 `wsd` 呈递路径 → 预期达到 **87–105 FPS**。
     - **Tier A2（中期结构突破，打破 100 FPS 墙）**：(1) **热线程短等待直驻 vCPU（消除 `VcpuPool` 移交与跨核迁移）**，(2) **`AMDHV.kext` 惰性 FPU/XSAVE（将 2.34 µs 硬件底噪压半至 ~1.0–1.3 µs）**，(3) **IOSurface VRAM 零 PCIe 拷贝呈递（及未来高人数世界按需引入 AMDHV Hypercall 直通主机 DXMT Thunk）** → 预期达到 **115–145 FPS（逼近 CrossOver/原生单核性能的 80%–90%）**，EAC 风险极低。
   - **Path B（CrossOver / 原生 Darwin Wine + 隔离 Linux EAC）**：
     - **B1（外部独立 Linux EAC 伴随进程）技术上不可行**：EAC 通过 `fork+exec+ptrace+INT3+dlopen` 将 7.76 MB 第二 Linux ELF 直接注入 `VRChat.exe` 地址空间内并与 `EOSSDK-Win64-Shipping.dll` 进程内协同完成服务端加密心跳。
     - **B2（单进程纯用户态 Darwin Wine + 嵌入式 Pocket Linux）被 XNU 锁死**：macOS x86-64 XNU 不提供 64 位 `FS_BASE`（glibc/EAC 必崩），`SIGSYS` 延迟反而慢于 AMDHV 且与 NT 编号冲突。
     - **B3（单进程原生 Darwin Wine 裸跑 + 进程内 AMDHV 沙箱专跑 EAC 线程）**是理论上唯一可触及 **125–160+ FPS（100% CrossOver 水平）** 的非绕过混合路线，但工程复杂度极高（需重构混合 ELF/Mach-O 加载器与 PE↔AMDHV 调用跳板），且面对 Epic CDN 热更新 EAC 模块的脆弱性极高，不建议作为近期主线。
   - **Path C（无 HVF 的用户态 `SYSCALL` 重写 / `zpoline` / DBI）**：**彻底死路**（macOS 禁止 0 地址映射令 `zpoline` 失效；XNU 无 64 位 `FS_BASE`；代码篡改/翻译缓存破坏 EAC 完整性，连 Apple Rosetta 2 都死在 `509/210`）。
   - **Path D（完整 Linux VM + `virtio-gpu`）**：虽可彻底消除全部 14.5 万/秒 syscall VM-Exit（理论 **110–135 FPS**），但**触发 EAC 虚拟机检测 `502` 风险极高**（WSL2 与 ARM HVF VM 均已被拒），且丧失 `wsd` 原生 MetalFX Spatial / `VoiceProcessingIO` / 零拷贝集成，性价比劣于 **Path A (Tier A2)**。

---

## 第一部分：Route 2 现状的定量性能剖析与每帧预算分解

### 1.1 实测基线与“优化前后翻倍”的因果校验

从 `build/perf/home-comparison.txt`、`build/perf/paired.log` 及各次运行日志中提取的完整配对数据如下（均在 VRChat Home 世界、单玩家、MetalFX Spatial 75% `1025×768 → 1367×1024` 条件下采集）：

| 指标 | 优化前 (`before-close`, `amdhv-run.baseline`) | 优化后 (`after-home`, `amdhv-run.pre-swarm`) | 变化幅度 | 备注 / 证据来源 |
| :--- | ---: | ---: | ---: | :--- |
| `wsd` 显示帧率（5,400 帧） | 29.86 FPS (`33.490 ms`) | 60.37 FPS (`16.564 ms`) | **+102.2%** (`-50.5%`) | 含一次 2,140 ms 窗口遮挡；剔除遮挡后 68 组均值 **`14.432 ms` (69.3 FPS)** |
| Neptune 提交帧率（5,400 帧） | 29.82 FPS (`33.535 ms`) | 68.87 FPS (`14.520 ms`) | **+131.0%** (`-56.7%`) | 末 30 组 **`13.169 ms` (75.9 FPS)**；最佳 10 组 **`7.184 ms` (139.2 FPS)** |
| Neptune `fence wait avg` | `2.678 ms` | `2.685 ms`（末 30 组 `2.281 ms`） | 基本不变 | 证明 GPU/DXMT 并非此前 30 FPS 的瓶颈 |
| `wsd` `submit → shown` 延迟 | `11.430 ms` | `12.908 ms`（中位数 `13.000 ms`） | +1.48 ms | 200 Hz 显示器（`5.0 ms` 周期）下高达 ~2.5 帧呈递延迟 |
| `wsd` MetalFX Spatial GPU 耗时 | `0.160 ms` | `0.160 ms` | 0% | RX 6900 XT 极度空闲 |
| 微基准 `clock_gettime`（有载 / 空闲） | `20.711 µs` / — | `3.383 µs` / `2.72–2.81 µs` | **-83.7%** | 禁用内联时回退至 `12.269 µs`（有载）/ `6.70–6.80 µs`（空闲） |
| 微基准 `futex_wake`（有载 / 空闲） | `22.018 µs` / — | `3.303 µs` / `2.71–2.76 µs` | **-85.0%** | 仅 `FUTEX_WAKE \| PRIVATE` 被内联 |
| 微基准 `futex_miss`（有载 / 空闲） | `20.036 µs` / — | `12.655 µs` / `6.80–6.89 µs` | -36.8% | 未内联，仍走完整 worker↔pthread 往返 |
| 微基准 `pingpong` 往返（有载 / 空闲） | `33.531 µs` / — | `22.793 µs` / `8.52–10.14 µs` | -32.0% | 受 LKD 管道唤醒 + 池化往返双重拖累 |

**关键因果印证**：对比优化前的 `build/perf/host.sample` (`amdhv-run [25319]`) 与优化后的 `build/perf/after.sample` (`amdhv-run [28160]`)：
- 优化前，`VcpuPool` 使用单一 `std::mutex` + `std::condition_variable`，导致 **`3,450` 个采样点（相当于 3.55 个满载核心！）卡死在 `__psynch_mutexwait`**，16 个 vCPU Worker 真正处于 `hv_vmx_vcpu_run_until` 内的总算力仅 `1,017` 采样（**1.05 核**）。
- 改用无锁 `PoolEvent` (`os_sync_wait_on_address`) + 部分内联系统调用后，`__psynch_mutexwait` 从 `3,450` 暴跌至 `10`（**-99.7%**），`hv_vmx_vcpu_run_until` 吞吐翻倍（`1.05 → 2.05` 核），VRChat 帧耗时直降 **`19.015 ms/帧`**（`33.535 → 14.520 ms`）！
- **这从反面铁证了一点**：在引擎和图形层纹丝未动的情况下，仅仅减少 `amdhv-run` 的系统调用与线程移交开销就砍掉了 19 ms/帧；而如后文所示，**剩余的 14.52 ms 中仍有巨大比例属于同类边界开销**。

---

### 1.2 Route 2 端到端数据流与每跳延迟拓扑

```mermaid
flowchart LR
    subgraph Guest["macOS Host Process: amdhv-run (HVF Ring-3 + liblkd)"]
        VRC["VRChat.exe (Unity IL2CPP)\n主线程 T_293862 (85.7% RunSlice)\n15x JobWorkers + 渲染线程 T_293964"]
        WINE["Linux voile-wine 11.0\nntdll / SRWLock(futex) / ntsync\nNeptune d3d11.dll + nptunix.so"]
        HVF["AMD-V / AMDHV.kext\n#UD SYSCALL Exit (~2.34 us)\n145.4k exits/s (2,111/frame)"]
        POOL["16-Worker VcpuPool\nPoolEvent 自旋 (15.3% CPU)\nFlushRegs 34x HVF calls + 4KB FP"]
        LKD["liblkd (macOS Host C)\n私有 futex 走 pipe (write+poll+read)\nvt_find VMA 树 + OpGetRegs 216B"]
        VRC --> WINE --> HVF
        HVF -->|"68.6% 内联 (3.3 us)"| LKD
        HVF -->|"31.4% 弹回 pthread (12.7 us)"| POOL --> LKD
    end

    subgraph IPC["UNIX Sockets + Shared Memory"]
        WS["wineserver (独立 AMDHV VM)\n10.4k syscalls/s (仅 24.8% 内联)"]
        VT["vtest.sock + SHM Ring\nNPT_MAX_FRAME_LATENCY=1\n(同步 fence 等 2.28–2.69 ms)"]
        WSDS["wsd.sock + 'DMTX' POSIX SHM"]
    end

    subgraph HostGfx["Native x86-64 macOS Host Daemons"]
        NPT["virgl_render_server\nnpt-ring-1 (21.7% nanosleep)\nlibdxmt-native.dylib (仅 4% 核)"]
        GPU["RX 6900 XT (Metal 3)\nVRAM Render -> PCIe CopyResource\n-> Shared Linear SHM"]
        WSD["wsd (Cocoa + MetalFX 0.16ms)\nCADisplayLink + CAMetalLayer\nsubmit->shown 12.9 ms (200Hz)"]
        NPT --> GPU -->|"DMTX SHM fd"| WSD
    end

    LKD <--> WS
    LKD <--> VT --> NPT
    LKD <--> WSDS --> WSD
```

---

### 1.3 进程与关键路径线程级剖析（`after.sample` vs `renderer.sample` vs `wineserver.sample`）

#### (1) `VRChat.exe` (`amdhv-run [28160]`, `after.sample`, 202 线程, 954 采样/线程 @ 2 ms/采样 ≈ 1.91 s)

对 `after.sample` 全部 202 条线程（16 条 `VcpuPool` Worker + 184 条 Guest `pthread` + `kevent` + `lkd_serve`）按采样数（每采样 = `2 ms`）逐线程拆解活跃（非睡眠）与阻塞时间，得到**关键路径线程画像**：

| 线程角色 / TID | 采样总数 | `RunSlice` 等待 (在 vCPU 上执行) | `RunThreadLoop` 自旋/移交 | `futex` 阻塞 (`poll` 管道) | `futex` 活跃 (`read` 等) | `ntsync` 阻塞 (`ulock`) | FD `poll` / Socket I/O | 架构定位与瓶颈含义 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| **`T_293862` (Main Thread)** | 954 | **818 采样 (85.7%)** | **28 采样 (2.9%)** | **88 采样 (9.2%)** | 2 | 0 | 16 | **绝对单核关键路径！** 几乎零空闲，直接决定 FPS 上限 |
| **`T_293919` (JobWorker #1)** | 954 | 251 采样 (26.3%) | **36 采样 (3.8%)** | 657 | 9 | 0 | 0 | 高频短任务，`SpinOv+FtxAc` 达活跃态的 **15.2%** |
| **`T_293964` (Render Thread)** | 954 | 188 采样 (19.7%) | 19 采样 (2.0%) | 738 | 0 | 0 | 4 (`vtest`) | Unity `GfxDeviceWorker` + Neptune 序列化，仅占 0.22 核 |
| **`T_293920..T_293933` (14× JobWorkers)** | 954×14 | 35–169 / 线程 | 6–30 / 线程 | 747–901 | 2–9 / 线程 | 0 | 0 | 15 个 Job Worker 全部通过 **私有 `futex`** 与主线程同步 |
| `T_294707` (同步/WSD 线程) | 954 | 28 | 7 | 0 | 0 | 812 | 105 | 典型 `ntsync` + 管道等待线程 |
| 其余 ~165 条后台线程 | 954×165 | 合计 < 250 | < 40 | >98% 睡眠 | — | >98% 睡眠 | >98% 睡眠 | 绝大多数时间休眠，却迫使引擎必须引入 16-Worker 池化 |
| **全部 184 条 Guest 线程合计** | 167,203 | **2,760 采样 (2.89 并发线程)** | **329 采样 (0.34 核)** | 126,594 | 100 | 25,751 | 11,617 | 16 个 vCPU Worker 中平均 **13.38 个处于空闲睡眠**！ |

**核心结构洞察**：
1. 尽管进程有 184 条 Guest 线程，但 **平均并发运行线程仅 2.89 条**（16 个 vCPU Worker 仅用了 18% 容量，没有任何 vCPU 队列饥饿），而为了容纳 184 条线程所引入的 `VcpuPool` 移交架构，反过来惩罚了最关键的 1–3 条热线程！
2. 帧率完全被 **`T_293862`（Unity 主线程）单核能力 + 其与 15 个 Job Worker 的 `futex` 屏障延迟**锁死。

#### (2) `after.sample` 全进程活跃（非睡眠）CPU 热点 TOP 榜（总计 2,998 采样 = **3.142 CPU 核**）

| 排名 | 函数 / 调用栈 | 活跃采样数 | 占活跃 CPU | 折合核心数 | 根因定位（源码与反汇编实证） |
| :-: | :--- | ---: | ---: | ---: | :--- |
| 1 | `hv_vmx_vcpu_run_until` (`WorkerMain`) | 1,954 | **65.2%** | 2.048 核 | 包含 **真实 Ring-3 客户机代码** + **14.54 万/秒 AMD-V VM-Exit/Entry 与 AMDHV XSAVE 内核开销** |
| 2 | `Engine::RunThreadLoop` (+414..452) | 264 | **8.8%** | 0.277 核 | `objdump` 证实 `0x100004420..57` 为 **`PoolEvent::Wait(256)` 的 `pause` 空转循环** |
| 3 | `VcpuPool::WorkerMain` (+3137..3193) | 195 | **6.5%** | 0.204 核 | `objdump` 证实 `0x100007680..cc` 为 **`PoolEvent::Wait(320)` 的 `pause` 空转循环**（与 #2 合计 **15.3% = 0.481 核**！） |
| 4 | `write ← lkd_task_wake ← wake_locked` | 69 | **2.3%** | 0.072 核 | `futex.c:282`：**私有 `futex` 唤醒竟然在写 UNIX 管道** (`wake_wr`)，而非 `os_sync_wake_by_address`！ |
| 5 | `read ← fx_sleep ← wait_multi` | 69 | **2.3%** | 0.072 核 | `futex.c:430`：**私有 `futex` 醒来后循环 `read()` 排空管道**（与 #4 合计 **4.6% = 0.145 核** + 极高唤醒延迟！） |
| 6 | `__ulock_wake` (`WorkerMain` 64 + `RunThreadLoop` 42) | 106 | **3.5%** | 0.111 核 | `PoolEvent::Post` 的内核唤醒开销（每完成一次非内联切片即触发） |
| 7 | `hv_vmx_vcpu_write_register` (`WorkerMain`) | 49 | **1.6%** | 0.051 核 | `objdump` 证实 `0x10000778a..cd` 在 `FlushRegsToVcpu` (`AmdhvEngine.cpp:171-173`) **每次切片无条件写 `XCR0 (0x32)` 及 `DR0..DR7 (0x29..)`**，比 `host.sample` 暴增 10×！ |
| 8 | `vt_find ← mm_check_range_mm` | 24 | **0.8%** | 0.025 核 | 每次 `lkd_user_read/write`（含内联取指、读 futex 字、写时间）均加读锁并遍历 AVL VMA 树 |
| 9 | `VmMem::LoadTls` | 19 | **0.6%** | 0.020 核 | 每次切片无条件 `memcpy` 32 位 IA32 GDT TLS 描述符（64 位进程永远为全零） |
| 10 | `hv_vmx_vcpu_{read,write}_fpstate` (`memmove`) | 19 | **0.6%** | 0.020 核 | 每次切片进出口拷贝 `4,096 B` XSAVE 缓冲区 |
| 11 | `swtch_pri ← lkd_sys_sched_yield` | 17 | **0.6%** | 0.018 核 | Wine `NtYieldExecution` 调用 `sched_yield` |
| 12 | `hv_vm_map ← HandleEptViolation` | 13 | **0.4%** | 0.014 核 | 惰性 NPT 缺页映射（含 2 MiB 分块与锁竞争） |
| 13 | `OpGetRegs ← lkd_syscall` (`memmove`) | 7 | **0.2%** | 0.007 核 | `dispatch.c:111` `user_dispatch()` 每次 syscall 都调用 `OpGetRegs` 整块拷贝 **216 B** 寄存器仅为了读 `r.rip`！ |

#### (3) `virgl_render_server` (`renderer.sample`) 与 `wineserver` (`wineserver.sample`)

> 注：`renderer.sample` (`01:33:20`)、`wineserver.sample` (`01:33:18`) 和 `host.sample` (`01:33:14`) 采集于优化前 30 FPS 基线时段，即使按帧率翻倍线性外推到 69 FPS，其负载依然远未饱和：

- **`virgl_render_server` (`renderer.sample`, 79 线程, 881 采样/线程 @ 2 ms/采样 ≈ 1.76 s)**：
  - 40 条 DXMT 工作线程中 39 条全睡眠，最忙的 `dxmt-encode-thr` (`T_258002`) 仅 **35/881 采样（4.0% 单核，外推至 69 FPS 约 9% 单核）**，另一编码/完成线程 `T_258003` 仅 **3 采样 + 46 采样 `waitUntilCompleted`**。
  - Neptune 主解码线程 `npt-ring-1` (`T_257998`)：589 采样睡在 `_pthread_cond_wait`，**191 采样（21.7%）耗在 `nanosleep`**、**39 采样（4.4%）耗在 `cthread_yield`/`swtch_pri`**（源自 `npt_ring.c:288` `npt_ring_relax` 在 ring 空闲但未达 `idle_timeout=1 ms` 时的指数退避休眠），真正执行 `npt_context_dispatch_one_command` + DXMT API 调用仅约 **~45 采样（~5% 单核，其中 `_mesa_hash_table_search` 对象查找占 >20%）**！
- **`wineserver` (`wineserver.sample`, 5 线程, 934 采样/线程 @ 2 ms/采样 ≈ 1.87 s)**：
  - 单线程 Guest `T_257476` 仅 **72/934 采样（7.7% 单核）** 在 `hv_vmx_vcpu_run_until` 中，651 采样睡在 `poll`；外推至 69 FPS（对应 `after-home/guest.log` 中 `pid=28144` 的 10,445 syscalls/s）约占 **15%–20% 单核**，尚非主瓶颈，但因为仅 24.8% 系统调用内联，其单次 IPC 延迟偏高。

---

### 1.4 真实运行态系统调用画像（`after-home/guest.log`）

`AmdhvEngine.cpp:326` 的采样窗口为 `2500 × g_slice_ticks`（`g_slice_ticks = 2 ms` → **精确 5.0 秒/窗**，已通过 181 组 WSI 总时长 `158.3 s` ÷ 33 窗 ≈ `4.8–5.0 s` 交叉验证）。取稳态末 8 窗平均值：

| 进程 | Linux 系统调用 (`nr`) | 速率 (次/秒) | 占比 | 每帧次数 (68.87 FPS) | 当前内联状态 | 来源与架构诊断 |
| :--- | :--- | ---: | ---: | ---: | :---: | :--- |
| **`VRChat.exe`** (`pid=28160`) | **总计** | **145,408 /s** | **100.0%** | **2,111.3** | **68.6% 内联** (`99.7k/s`) | **31.4% (`45.7k/s`) 仍弹回 pthread！** |
| | `futex` (`202`) | **73,204 /s** | **50.34%** | **1,062.9** | ~50.4% 内联 | Wine `SRWLock`/`RtlWaitOnAddress` 支撑 Unity JobSystem：约 `36.9k/s` `WAKE_PRIVATE` 内联；**约 `36.3k/s` `WAIT_PRIVATE`/`WAIT_BITSET`/`EAGAIN` miss 全部弹回 pthread**！ |
| | `clock_gettime` (`228`) | **60,273 /s** | **41.45%** | **875.2** | 内联 (仍 VM-Exit!) | Unity `QueryPerformanceCounter`/帧定时/GC；**因 `LkdLoader.cpp` 无 `AT_SYSINFO_EHDR` vDSO，每次白付 `~3.38 µs` VM-Exit！** |
| | `write` (`1`) | 2,203 /s | 1.51% | 32.0 | 未内联 | `wineserver` 请求、`wsd`/Neptune socket、eventfd |
| | `getrusage` (`98`) | **2,113 /s** | **1.45%** | **30.7** | **未内联** | **精确等于 `sched_yield` 的 2.000×！** Wine `NtYieldExecution` 每次 yield 前后各调一次 `getrusage(RUSAGE_THREAD)`（见 `lkd/src/task/sys.c:178`），导致一次空转 yield 耗 `~32 µs` |
| | `ioctl` (`16`) | 1,966 /s | 1.35% | 28.5 | **未内联** | **`/dev/ntsync` 已启用！** 但非阻塞的 `SEM_RELEASE`/`EVENT_SET`/`MUTEX_UNLOCK` 未内联 |
| | `rt_sigprocmask` (`14`) | 1,519 /s | 1.04% | 22.0 | 内联 | Wine `wineserver` 调用前后屏蔽信号 |
| | `read` (`0`) | 1,493 /s | 1.03% | 21.7 | 未内联 | `wineserver` 应答、socket 读取 |
| | `sched_yield` (`24`) | 1,056 /s | 0.73% | 15.3 | 内联 | Wine `NtYieldExecution` |
| **`wineserver`** (`pid=28144`) | **总计** | **10,445 /s** | **100.0%** | **151.7** | **24.8% 内联** | `ioctl` 1.76k、`read` 1.54k、`clock_gettime` 1.33k、`epoll_pwait2` 1.25k、`gettimeofday` 1.25k、`getsockopt` 0.90k、`write` 0.62k、`epoll_ctl` 0.24k |

---

### 1.5 四大子系统每帧预算定量分解（全进程算力 vs 主线程关键路径）

结合 `after.sample`（3.142 活跃核）、微基准（`docs/01` 硬件 VM-Exit 底噪 `2.34 µs`；空闲主机实测与 `paired.log` 负载态单次耗时）以及 `after-home` 稳态系统调用速率，我们可同时收紧**全进程多核 CPU 预算**与**决定 FPS 的主线程壁钟关键路径预算（`14.520 ms/帧`）**：

#### 表 A：全进程多核 CPU 预算（`VRChat.exe`，合计 `3.142 核` = `45.62 core-ms/帧`）

| 归属子系统 | 活跃核占比 | 折合核心数 | 折合 `core-ms/帧` | 计算依据与收紧区间 |
| :--- | ---: | ---: | ---: | :--- |
| **(a) AMD-V / HVF VM-Exit + XSAVE + 池化状态同步** | **31.8% – 34.4%** | **1.00 – 1.08 核** | **14.5 – 15.7** | • 硬件 VM-Exit + AMDHV 2440B XSAVE：`145.4k/s × 2.34–2.75 µs` ≈ **`0.34–0.40 核`**（隐含在 `hv_vmx_vcpu_run_until` 内）<br>• `PoolEvent::Wait` `_mm_pause` 自旋：`459/954` = **`0.481 核`**<br>• `PoolEvent::Post` `__ulock_wake` (`0.111 核`) + `XCR0/DR/LoadTls/FP/VMCS/hv_vm_map` (`0.118 核`) ≈ **`0.23 核`** |
| **(b) LKD 系统调用翻译 + 私有 futex 管道 + VMA/SUD** | **12.2% – 13.8%** | **0.38 – 0.43 核** | **5.5 – 6.3** | • 私有 futex 管道 `write`+`read` (`138/954`) = **`0.145 核`**<br>• `vt_find` + `mm_check_range` + `OpGetRegs` + `lkd_syscall` + `swtch_pri` + socket/pipe 宿主调用 ≈ **`0.24–0.28 核`**<br>*(另：独立进程 `wineserver` 约占 `0.15–0.20 核`)* |
| **(c) 图形管线（Guest Neptune 序列化 + 宿主 Server/DXMT/wsd）** | *(跨进程)* | 客户机内 ~0.15 核<br>+ 宿主 ~0.25 核 | 客户机 ~2.2<br>+ 宿主 ~3.6 | • `T_293964` 总 `RunSlice` 为 `0.197 核` (`2.86 core-ms/帧`，含 Unity `GfxDeviceD3D11` + Neptune 编码)<br>• 宿主 `virgl_render_server` (`npt-ring-1` + DXMT) 外推至 69 FPS 仅 ~`0.18–0.25 核` + `wsd` ~`0.05 核` |
| **(d) 真实 Unity IL2CPP / Wine Guest Ring-3 CPU 计算** | **51.5% – 55.0%** | **1.62 – 1.73 核** | **23.5 – 25.1** | `hv_vmx_vcpu_run_until` (`2.048 核`) 减去硬件 VM-Exit/XSAVE (`0.34–0.40 核`) = **`1.65–1.71 核`**（含少量 Guest 侧 Neptune 序列化与 NPT TLB-miss 惩罚） |

#### 表 B：决定 FPS 的单帧壁钟关键路径分解（`14.520 ms/帧` @ 68.87 FPS，以主线程 `T_293862` 为轴）

| 关键路径分量 | 估计单帧耗时 | 占帧时间比例 | 定量界定依据 |
| :--- | ---: | ---: | :--- |
| **(a1) 主线程 `clock_gettime` 无 vDSO VM-Exit** | **`1.0 – 1.5 ms`** | 7% – 10% | 全进程 875 次/帧，主线程占比 ~35%–50%（~300–440 次 × `3.38 µs`）+ I-cache/TLB 抖动 |
| **(a2) 主线程 `futex` + 其他系统调用 VM-Exit 与 `VcpuPool` 移交/自旋/寄存器刷写** | **`2.2 – 3.5 ms`** | 15% – 24% | `T_293862` 实测 `RunThreadLoop` 自旋 `0.43 ms` + 约 150–250 次非内联 `futex`/syscall 移交（每次 `9–12 µs`）+ ~200 次内联 `futex_wake` + 每次切换冷 L1/L2/TLB 损耗 |
| **(b) 主线程阻塞等待 JobWorkers / `wineserver`（被 LKD 管道 futex `22.8 µs` 往返拉长）** | **`1.1 – 1.6 ms`** | 8% – 11% | `T_293862` 实测 `88/954` 采样 (`9.2%` = `1.34 ms/帧`) 阻塞在 `poll ← fx_sleep`，其中相当比例是 15 个 Job Worker 反复管道唤醒+池化重启的尾部延迟累积（以及 `12/954` 采样 = `0.18 ms/帧` `fd_poll`） |
| **(c) Neptune 同步 fence 阻塞 (`NPT_MAX_FRAME_LATENCY=1`) 与显示链路** | **`0.5 – 2.5 ms`** *(部分与主线程重叠)* | 3% – 17% | `npt_swapchain.c:245` 在 `Present()` 上同步 `npt_gsc_backpressure_wait` 均值 **`2.28–2.69 ms/帧`**；Unity 多线程渲染下该等待落在 `GfxDeviceWorker` (`T_293964`) 上，但当 `NPT_MAX_FRAME_LATENCY=1` 卡住双缓冲时会在帧末反向阻塞主线程等待渲染线程；此外 `wsd` `CADisplayLink` 增加额外 **`~6–8 ms` 端到端输入显示延迟**（`submit→shown 12.9 ms`） |
| **(d) 真实 Unity IL2CPP / Wine 主线程 Ring-3 计算（含 NPT 2D 页表缺页惩罚）** | **`7.0 – 9.0 ms`** | **48% – 62%** | 扣减 (a)–(c) 后剩余真实负载；对应无边界损耗理论天花板 **`111 – 143 FPS`**，与 `after-home` 最佳 10 组 `139.2 FPS`（`7.184 ms`）高度一致 |

> **附带系统性隐患 — AMDHV 并发 VM 槽位耗尽 (`0xfae94005` = `HV_NO_RESOURCES`)**：
> 在 `after-home/guest.log` 与 `before-close/guest.log` 中，启动阶段分别创建了 19 / 22 个独立 Linux 进程（`sh`, `wineserver`, `services.exe`, `winedevice.exe`, `plugplay.exe`, `svchost.exe`, `rpcss.exe`, `explorer.exe`, `start_protected_game.exe`, `VRChat.exe` 等），每次 `fork` 子进程均须调用 `hv_vm_create()`，触发了 1–2 次 **`fork child hv_vm_create failed: 0xfae94005`**。虽然关键游戏进程侥幸存活，但这是 Route 2 “一进程一 VM”模型的固有脆性点。

---

## 第二部分：突破性架构路线深度评估（对标 CrossOver 与 EAC 约束）

### 2.0 基准锚点：CrossOver（原生 macOS Wine）为何快？又为何不能直接跑 VRChat？

#### 为什么 CrossOver 在 9800X3D + RX 6900 XT 上可以逼近 Windows 原生速度？
审查本地 `runtime/voile-v26.3.0-28/lib/wine/x86_64-unix/` 与 `upstream/voile-lkd/docs/journal/wine-macos-bridge.md` 可知，原生 x86-64 macOS Wine（在我们的 x86-64 Hackintosh 上**无需 Rosetta 2，直接裸跑 Zen 5**）具备 4 项 Route 2 目前缺失的结构红利：
1. **零 VM-Exit**：PE `ntdll.dll` 调用 Unix `ntdll.so` 直接通过用户态 `callq *0x7ffe1000`（`~20–50 ns`），无任何 Hypervisor 陷入；`QueryPerformanceCounter` 直接读 macOS commpage `mach_absolute_time`（`~15 ns`）。
2. **原生同步与零池化**：每个 Windows 线程直接是原生 Darwin pthread，同步通过 `WINEMSYNC=1`（Mach semaphore）与原生 `os_sync_wait_on_address`（`~1.0–1.5 µs` 唤醒），零 16-vCPU 移交、零自旋、零跨核迁移。
3. **进程内直连 DXMT（零 Neptune 序列化与零 PCIe 往返）**：`d3d11.dll → __wine_unix_call → winemetal.so → Metal.framework → winemac.drv CAMetalLayer` 全在**同一进程、同一 VRAM 空间内完成**——彻底消除了 Neptune 813 种命令的编码/解码、对象哈希表查表、`vtest` socket/ring 唤醒、离散 RX 6900 XT 上 `CopyResource` 到 `MTLStorageModeShared` 线性纹理的 PCIe 往返、以及 `wsd` 二次合成延迟。
4. **单级硬件页表（无 NPT）**：省去了 AMD-V 4 级嵌套页表（NPT）在 257 MB `GameAssembly.dll` + 34 MB `UnityPlayer.dll` 上的额外 TLB-miss 开销（通常价值 3%–8% IPC）。

#### 那么，VRChat 究竟为何死死绑在 Linux 运行时上？（基于本仓二进制取证的 4 条铁证）

直接检查 `runtime/VRChat/start_protected_game.exe`、`runtime/VRChat/VRChat_Data/Plugins/x86_64/EOSSDK-Win64-Shipping.dll` 以及 `upstream/voile-lkd/docs/journal/eac-probes-digest.md`：

1. **铁证 1（显式封杀 macOS Wine）**：`start_protected_game.exe` 调用 `ntdll!wine_get_host_version()`，一旦检测到 Darwin 即直接报错退出——二进制内原文字符串为 `"Running under Wine on MacOS which is currently unsupported."`。即使伪造 `wine_get_host_version` 返回 `"Linux"`，引导器也会立即切入 `linux64` 分支。
2. **铁证 2（Windows PE 自己直接执行裸 Linux `SYSCALL` 并 `dlopen` 13.8 MB Linux ELF）**：`start_protected_game.exe` 从 Epic CDN 下载并解码 ~13.8 MB 的 x86-64 Linux `ET_DYN` ELF（含 230 个 glibc 导入），然后 **PE 代码自身直接执行裸 `syscall` 指令**（同系列 EOS 引导器在 `wine-macos-bridge.md` §2.8 的实测调用桥位于 `0x14004b9ff`，调用 `nr=319` `memfd_create`、`nr=1` `write`、`nr=39` `getpid`、`nr=257` `openat("/proc/<pid>/maps")`），扫描 `/proc/self/maps` 定位真实 ELF64 `libc.so.6` 并调用 **`__libc_dlopen_mode("/proc/self/fd/N")` 将 Linux ELF 载入自身进程**！
   - 在原生 macOS Wine 中，裸 `syscall` 触发 XNU `SIGSYS`，被 Wine 的 `sigsys_handler` 错派发给 NT 系统调用表（`nr=1` 变成 `NtWorkerFactoryWorkerReady` 触发异常，`nr=319` 超界返回 `STATUS_INVALID_SYSTEM_SERVICE`，见 `wine-macos-bridge.md` §2.8）。
3. **铁证 3（29 步跨进程 `ptrace` + `INT3` 注入 7.76 MB 第二 Linux ELF 至 `VRChat.exe` 进程内）**：

```mermaid
sequenceDiagram
    participant Boot as "start_protected_game.exe (PE + 13.8 MB ELF #1)"
    participant Child as "Forked Child -> execve(wine-preloader) -> VRChat.exe"
    participant EOS as "VRChat.exe 内 EOSSDK-Win64-Shipping.dll"

    Boot->>Boot: 裸 syscall memfd_create(319)+write(1), 读 /proc/self/maps 找 libc.so.6, dlopen 载入 ELF #1
    Boot->>Boot: 探测 /proc/ppid/{comm,exe,cmdline,status} (要求 Wine PID >= 2) 及 DMI/PCI/CPUID
    Boot->>Child: clone(0x1200011) fork
    Child->>Child: prctl(PR_SET_DUMPABLE, 0), ptrace(PTRACE_TRACEME), tgkill(SIGSTOP)
    Boot->>Child: PTRACE_SETOPTIONS(0x11: TRACESYSGOOD | TRACEEXEC)
    Child->>Child: memfd_create 写 7.76 MB ELF #2 (无 CLOEXEC), 验签 VRChat.exe -> execve(wine-preloader)
    Boot->>Child: PTRACE_SYSCALL 跟踪 23 次调用至 prctl(PR_SET_NAME), 读 /proc/child/maps + PEEKDATA 解析 _start 与 dlopen
    Boot->>Child: POKEDATA(0xCC INT3) 于 _start -> CONT -> SIGTRAP(0x57f)
    Boot->>Child: 恢复指令 + GETREGSET(NT_PRSTATUS 216B + NT_PRFPREG 512B), 栈上写 /proc/self/fd/34 与假返回地址 9, SETREGSET 调 dlopen -> SIGSEGV(0xb7f)
    Boot->>Child: 读 dlopen 返回值(RAX) -> 恢复原寄存器 -> CONT(0), 回调 301 后引导器退出
    Note over Child,EOS: 7.76 MB Linux ELF #2 永久驻留于 VRChat.exe 进程内
    EOS->>Child: EOS_AntiCheatClient_BeginSession / ReceiveMessageFromServer
    Child-->>EOS: 进程内校验内存映射、模块完整性并签发 Epic 服务端加密心跳
```

4. **铁证 4（持续运行期进程内完整性与心跳绑定）**：引导器退出后，`VRChat.exe` 加载的 `EOSSDK-Win64-Shipping.dll` 导出并调用 `EOS_AntiCheatClient_BeginSession`、`PollStatus`、`ReceiveMessageFromServer`、`AddNotifyClientIntegrityViolated`，与**驻留在同一虚拟地址空间内的 7.76 MB Linux ELF #2** 协同响应 VRChat 服务器的反作弊挑战。一旦该 ELF 未在 `VRChat.exe` 进程内运行，客户端直接返回 `EOS_AntiCheat_ClientProtectionNotAvailable`，无法进入受保护实例。

---

### 2.1 Path A — Route 2 架构跃迁（保留 AMDHV + Linux Wine，系统性消除边界穿越）

Path A 保留“x86-64 Linux Wine + 100% 完整 Linux EAC 契约”这一已经跑通 `301` 的核心地基，分**两个代差层级**消除边界税：

#### Tier A1：即刻可落地的高 ROI 工程突破（零 ABI 风险）
1. **Guest Ring-3 vDSO（`AT_SYSINFO_EHDR` + 只读 `[vvar]` 时间基页）**：
   - 9800X3D 已实测具备 `TSCI`（Invariant TSC，`4,700,005,625 Hz`）、`mach_timebase_info = 1/1`，且 AMDHV 内 guest `RDTSC` 与宿主 `CLOCK_UPTIME_RAW` 零偏移。
   - 映射标准的 `linux-vdso.so.1`（导出 `__vdso_clock_gettime`、`__vdso_gettimeofday`、`__vdso_time`、`__vdso_getcpu`）后，VRChat 的 **`60,273/s` `clock_gettime`**（占总 VM-Exit 的 **41.5%**）和 `wineserver` 的 **`2,586/s`** 时钟调用将从 **`3,383 ns` 骤降至 `~15–20 ns`（零 VM-Exit）**。
2. **LKD 私有 `futex` 全面迁移至原生 `os_sync_wait_on_address`（`ULOCK`）**：
   - 将 `futex.c:282, 428-430` 的管道 `write`/`poll`/`read`（当前占全进程活跃 CPU 4.6% 且超时被圆整到 1 ms）替换为 `OS_SYNC_WAIT_ON_ADDRESS_NONE` / `OS_SYNC_WAKE_BY_ADDRESS_ANY`，利用每任务嵌入式 sleeper 复用现有 `lkd_sig_wake_hook` 响应信号/踢出，消除 `g_priv.alloc_lock` 全局锁与 0-waiter 时的 `bucket_lock`。
3. **修复引擎与 LKD 热路径冗余开销**：
   - 消除 `FlushRegsToVcpu` 每次切片无条件写 `XCR0` + `DR0..DR7`（49 采样）与零值 `LoadTls`（19 采样）；按 worker 缓存上次运行的 `GuestThread*`，同任务回归时跳过冗余状态加载。
   - 扩大内联覆盖：`FUTEX_WAIT(_PRIVATE)` / `WAIT_BITSET` 的 `*uaddr != val`（`-EAGAIN`）快速失配、全部非阻塞 `futex` 操作、非阻塞 `ntsync` ioctl（`SEM_RELEASE`/`EVENT_SET`/`RESET`/`MUTEX_UNLOCK`）、以及把 `thread_rusage` 缓存移到 `lkd_task` 后内联 `getrusage(RUSAGE_THREAD)`（直接砍掉 `NtYieldExecution` 的 `2,113/s` 弹跳！）。
   - 收敛 `PoolEvent::Wait` 自旋预算（当前狂烧 **459 采样 = 0.481 核 = 15.3% 活跃 CPU**）；修复 `dispatch.c:111` 每次 syscall 整块拷贝 216 B `OpGetRegs`；为 `lkd_mm_check_range` 增加按 `vma_seq` 校验的每线程 VMA 缓存（消除 `vt_find` 25 采样）。
4. **图形与显示链路立即可调项**：
   - 将 `run-wine-x86.sh` / `launch-vrchat-x86.sh` 默认 `NPT_MAX_FRAME_LATENCY=1` 放宽为 **`2`**（利用已有 3-image 交换链消除 `2.28–2.69 ms/帧` 的同步 fence 阻塞）；
   - 修复 `npt_ring_relax` 无门铃唤醒导致的 `21.7%`（191/881 采样）`nanosleep` 与 `npt_context_lookup_object_impl` 缓存失效；在 DXMT 中实现 `SetThreadPriority` → `QOS_CLASS_USER_INTERACTIVE`；
   - 优化 `wsd.m`：在 GPU fence 完成时即刻提交 drawable 而非死等下一 `CADisplayLink` 节拍，可将 `submit → shown` 从 `12.9 ms` 压缩至 `~5–7 ms`。

- **Tier A1 现实天花板**：VRChat Home 帧耗时从 `14.52 ms`（68.9 FPS）降至 **`~9.5 – 11.5 ms`（87 – 105 FPS）**。
- **为什么 Tier A1 会撞在 ~100 FPS 墙上？** 即使 vDSO 消灭了 41.5% 的 VM-Exit，剩下的 **~45k–65k/s 真实阻塞/唤醒 `futex` + I/O** 依然要跨两道硬墙：(1) 每次 VM-Exit 必付的 **`2.34 µs` AMDHV XSAVE 底噪**；(2) 每次真实睡眠/唤醒必付的 **vCPU Worker ↔ Guest pthread 移交（全量寄存器/4 KiB FP 保存恢复 + 跨物理核迁移致 L1/L2/TLB 变冷）**。

#### Tier A2：Route 2 内部结构性架构突破（冲破 100 FPS 天花板）

| 突破项 | 核心机制设计 | 预期单帧收益 | 工程复杂度 | EAC 风险 |
| :--- | :--- | :--- | :---: | :---: |
| **A2.1 热线程“短等直驻 vCPU”（打破 16-Worker 移交墙）** | 实测 `after.sample` 中 16 个 vCPU Worker 平均 **13.4 个处于空闲**！当 `!backlogged`（无其他可运行任务排队）时，对于 `FUTEX_WAIT_PRIVATE` 与 `ntsync` 短等待，**直接让当前持有 `hv_vcpuid_t` 的 Worker 在不执行 `SyncRegs`、`read_fpstate` 和 `PoolEvent` 移交的情况下，就地执行带短超时（例如 `200–500 µs`）的 `os_sync_wait_on_address_with_timeout`**；一旦超时、或收到信号/kick、或新任务入队导致 `queued_ > 0`（唤醒该 worker），才做快照并退还给 Guest pthread！完全遵守“vCPU 不离创建线程”的 HVF 铁律。 | **-1.5 – 2.5 ms/帧**<br>（`pingpong` 压至 `~4.5–5.5 µs`，消除主线程 L1/L2/TLB 跨核抖动） | **中**（~400 LOC，需严密处理 fork 屏障与信号中断） | **无**（纯宿主机调度，Guest 完全无感） |
| **A2.2 `AMDHV.kext` 惰性 FPU / 轻量 VM-Exit** | `docs/01` 已定位 `2.34 µs` VM-Exit 增量中大头是 `AMDHV::run()` 每次 `hv_vcpu_run` 迫切保存/恢复全部 `2,440 B` Zen 5 XSAVE 状态。在开源 `AMDHV.kext` 中引入**惰性宿主 FPU 重载**（仅在内核/用户态真正触碰 FPU 或切换线程时才 `XRSTOR` 宿主 XSAVE，或为纯整数 syscall 出口提供跳过 FPU 回写的快速标志），可将单次 VM-Exit 压至 **`~1.0 – 1.3 µs`**。 | **-0.8 – 1.5 ms/帧**<br>（所有剩余 70k–80k/s VM-Exit 耗时直接减半） | **中-高**（需修改并重签本地 Hackintosh `AMDHV.kext`） | **无** |
| **A2.3 图形零 PCIe 拷贝（IOSurface）与按需 AMDHV Hypercall 直通 DXMT Thunk** | **第一步（必做）**：将 `libdxmt-native.dylib` + `neptune` + `wsd` 的交换链导出句柄从 POSIX `shm_open` (`MTLStorageModeShared` 经 PCIe 往返！) 升级为 **VRAM 驻留 `IOSurface`**（`docs/03` 已在 RX 6900 XT 上实测通过），彻底消除 1440p/4K 下 `14.75–33.2 MB × 2/帧` 的 PCIe 拷贝。<br>**第二步（高人数世界按需）**：由于 `amdhv-run` 拥有 **1:1 `GVA == GPA == HVA` 零拷贝内存**，可在 `VRChat.exe` 首次 `D3D11CreateDevice`（已越过 EAC `fork` 阶段！）时，通过一条自定义 `VMMCALL`/保留 syscall 号 + 无锁共享命令环，直接从 `d3d11.dll` 宿主 thunk 到本地 `libdxmt-native.dylib`，彻底甩掉 Neptune 813 命令编码/解码与 `virgl_render_server` 进程。*注：当前 Home 世界中 `npt-ring-1` 仅占 ~5%–10% 核，该步在 Home 仅省 ~0.5–1.0 ms，但在 50 人公开房高 DrawCall 场景下收益巨大。* | Home: **-0.5 – 1.2 ms**<br>高分辨率/大房: **-2.0 – 5.0 ms** | 第一步：**低-中**<br>第二步：**高**（需维护 fork 后惰性 Metal 初始化与 Wine PE/unixlib ABI） | **极低**（不碰游戏/EAC 代码；`d3d11.dll` 本就已替换为 Neptune PE） |
| **A2.4 治理 `0xfae94005` VM 槽位耗尽（评估宿主原生 `wineserver`）** | **短期推荐**：在 `fork_child` 处延迟 `hv_vm_create()` 至首次执行（避免刚 `fork` 就 `exec`/退出抢占槽位），并对 `HV_NO_RESOURCES` 做退避重试，同时给 `wineserver` 开启 vDSO + 内联 `ioctl`/`getsockopt`/`epoll_ctl`。<br>**关于移植原生 macOS `wineserver`**：尽管可省 1 个 VM 槽和 `10.4k/s` VM-Exit，但原生 `wineserver` 需重写适配 `liblkd` 的 `ntsync.shm` 管道 inode 锚点与 `fdrec` 跨进程语义，工程量高而单帧收益仅 **~0.2–0.5 ms**，ROI 不高，不优先推荐。 | **-0.2 – 0.5 ms/帧** + 根治启动随机失败 | 惰性创建：**低**<br>原生 wineserver：**高** | **无** |

- **Path A (Tier A1 + A2) 综合天花板**：VRChat Home 达 **`115 – 145 FPS` (`6.9 – 8.7 ms/帧`)**，达到原生 CrossOver/Windows 在 9800X3D 上单核帧率的 **~80%–90%**，且保留 100% 原生 MetalFX Spatial、CoreAudio `VoiceProcessingIO` 与零违规 EAC 兼容性。

---

### 2.2 Path B — 混合 macOS Wine（CrossOver / Darwin Wine + 进程内 DXMT）+ 隔离 Linux EAC

针对“能否让 CrossOver 原生跑 VRChat + DXMT，仅把 EAC 隔离到 Linux 运行时”这一核心设想，我们必须将其严格拆解为三种具体技术形态分别判定：

#### 形态 B1：CrossOver 原生跑 `VRChat.exe` + 独立进程（AMDHV）跑 Linux EAC 伴随容器
- **判定：技术上不可行（Hard Architectural Blocker）。**
- **硬证据**：
  1. 如 §2.0 铁证 3 所示，EAC 不是独立守护进程，而是由引导器通过 `PTRACE_POKEDATA` + `dlopen("/proc/self/fd/34")` **将 7.76 MB Linux ELF #2 强行注入 `VRChat.exe` 自身进程地址空间**。
  2. `VRChat.exe` 进程内的 `EOSSDK-Win64-Shipping.dll` 直接与该同进程 ELF #2 通信并签发服务端加密心跳；跨进程剥离会导致 `EOS_AntiCheat_ClientProtectionNotAvailable`。
  3. 试图通过伪造/中继 EOS 心跳欺骗服务器既违反反作弊合规底线，又无法通过 EAC 对游戏进程内存映射、模块签名与代码完整性的实时校验（必遭踢出或封禁）。

#### 形态 B2：单进程纯用户态双人格（Darwin Native Wine + 嵌入式 Pocket Linux `liblkd`，无 HVF）
- **判定：被 macOS x86-64 XNU 内核锁死（Blocked by XNU）。**
- **硬证据**：
  1. **`FS_BASE` 缺失**：虽然 9800X3D 硬件支持 `RDWRFSGS` (`sysctl machdep.cpu.leaf7_features`)，但 macOS x86-64 XNU **无 `arch_prctl(ARCH_SET_FS)` 接口，且内核线程上下文切换不保存/恢复 64 位 `FS_BASE`**；而 13.8 MB / 7.76 MB EAC ELF 导入 230 个 glibc 符号，强依赖 `%fs:0x28` 栈金丝雀与 `%fs:0x0` TLS。`i386_set_ldt` 仅支持 32 位地址（< 4 GiB），无法承载 64 位 glibc。
  2. **`SIGSYS` 陷阱与编号冲突**：裸 Linux `syscall` 在 XNU 上走 `SIGSYS`（延迟 5–15 µs，且不保留 `RCX`/`R11`），与 Wine NT 系统调用号 `0x000..0x102` 重叠。
  3. **双 C 运行时冲突**：同一进程内同时存在 `libSystem.B.dylib`（管理 Darwin Wine/Metal/AppKit 线程）与 Linux `glibc`/`ld.so`（管理 EAC ELF 线程），堆、信号处理器、线程局部存储全面冲突。

#### 形态 B3（唯一理论可行混合形态）：单进程原生 Darwin Wine 裸跑 + 进程内 AMDHV 沙箱专跑 Linux EAC 线程
这是一个在 x86-64 Hackintosh 上独有的精巧构想：在**同一个 macOS 进程**内，让 Unity 主线程、15 个 Job Worker、渲染线程、Darwin `ntdll.so` 与进程内 DXMT (`winemetal.so → Metal`) **全部以原生 macOS 线程裸跑**（享受 100% CrossOver 性能），仅在进程内创建一个轻量 `AMDHV` 虚拟机（1:1 映射同一进程内存），专门用来承载 `start_protected_game.exe` 引导器以及注入后的 **1–2 条 7.76 MB Linux EAC ELF 监控线程**（从而用硬件 VMCB 完美解决 `FS_BASE` 与 Linux `SYSCALL` 问题！）。

- **理论性能天花板**：**`125 – 160+ FPS`**（几乎 100% 等同原生 CrossOver + 进程内 DXMT）。
- **但存在 4 个极其严峻的工程深水区与 EAC 脆弱点**：
  1. **PE (`EOSSDK`) ↔ Linux ELF 同步调用边界未知且危险**：若 `EOSSDK-Win64-Shipping.dll` 通过 socket/pipe/shm 异步联系 ELF #2，边界清晰；但若任何一处通过函数指针**在裸跑的 Darwin 线程上直接 `call` 入 7.76 MB Linux ELF 代码**，该线程一碰 `%fs:0x28` 就会立刻 `SIGSEGV`（必须用 `PROT_NONE` 页错误自动捕获并把该线程切入 AMDHV vCPU 执行，返回后再切回裸跑——复杂度爆炸！）。
  2. **启动期 `ptrace` 衔接难题**：引导器要求 `fork + execve(wine-preloader)`，在子进程 `prctl(PR_SET_NAME)` 处注入 `dlopen`，这意味着子进程启动前 500 ms 必须是受 LKD 追踪的 Linux ELF 态，注入成功后再“借壳”切换为 Darwin Mach-O Wine 与 Metal——需深度魔改 CrossOver/Wine 启动器。
  3. **内存映射双向同步**：Darwin Wine 通过 `mach_vm_allocate`/`mmap` 分配的每一页、加载的每一个 Mach-O `.dylib`（`Metal.framework`、`libdxmt`），都必须同步维护到 LKD VMA 树和 AMDHV NPT 中，否则 EAC 扫描游戏内存时会缺页或发现地址空间不一致。
  4. **极高的 EAC 回归/兼容性风险**：Epic CDN 随时静默推送新版 13.8 MB EAC 模块；混合进程中暴露的 Mach-O 映射、非标准 loader 布局或微小的信号/上下文差异，随时可能触发 `509/210` 甚至误判异常环境。
- **综合结论**：Path B3 虽然在理论上比 Path A2 高出最后 ~10%–15% 性能，但**研发周期长达数月、维护成本极高、EAC 抗更新能力差**。仅当 Path A2 完全落地后仍不满足需求、且团队愿意长期维护自定义 Darwin-Linux 双人格 Wine 分支时才值得探索。

---

### 2.3 Path C — 无 HVF 的 macOS 纯用户态 Linux x86-64 执行（二进制重写 / `zpoline` / DBI / `mach_exception`）

深入复核 `docs/01-hvf-user-elf-design.md` §7 并结合本仓 EAC 取证，结论明确：**Path C 在 x86-64 macOS + EAC 场景下是彻底死路**，同时撞上 4 堵不可逾越的硬墙：

1. **`zpoline` 在 macOS 上原理性不可行**：Linux 上 `zpoline` 依赖 `vm.mmap_min_addr=0` 映射虚拟地址 `0x0000` 放置 NOP 滑梯，将 2 字节 `0F 05` (`syscall`) 就地改写为 `callq *%rax` 跳入 `0x0000`。但 macOS XNU 内核硬编码禁止映射 0 页（即使 `-Wl,-pagezero_size,0x1000` 最低也只能从 `0x1000` 起映射），`zpoline` 无法成立。
2. **传统二进制改写与 DBI 必毁 EAC 完整性且拉垮计算性能**：
   - `0F 05` 仅 2 字节，无法就地塞入 5 字节 `call rel32`，必须做全量 x86→x86 动态二进制翻译/插桩（DBI，如 DynamoRIO / QEMU TCG）。
   - **致命伤 1（EAC 必死）**：任何修改 Guest 代码字节或维护翻译缓存的方案都会撞上 EAC 混淆代码自检与 `PTRACE_POKEDATA(INT3)` 缓存失效——**连 Apple 官方硬件级优化的 Rosetta 2 都因 `POKEDATA` 翻译片段失效和地址 9 `SIGSEGV` 绕行而在 `509/210` 上全军覆没**（`eac-probes-digest.md` §3.4）。
   - **致命伤 2（性能倒退）**：x86→x86 DBI 会给 Unity IL2CPP 纯计算带来 15%–40% 的吞吐损耗，得不偿失。
3. **`mach_exception` / `SIGSYS` 陷阱反而更慢且语义残缺**：裸 `syscall` 触发 XNU `SIGSYS` 往返耗 **`5–15 µs`**（**比 AMDHV 内联 `2.7–3.3 µs` 慢 2–5×**），且 XNU 递送 `SIGSYS` 时不保存 `RCX`/`R11`，更无法区分非 class-0 的错误调用。
4. **XNU `FS_BASE`/`GS_BASE` 与 32 位兼容模式缺失**：同 §2.2 形态 B2，XNU 独占 `GS_BASE`、不保留 64 位 `FS_BASE`、且自 macOS 10.15 起彻底删除了 32 位用户态段描述符/WoW64 兼容执行；而 AMDHV 在 VMCB 硬件层天然完美隔离 `FS_BASE`/`GS_BASE` 与兼容模式。

---

### 2.4 Path D — 完整 Linux 虚拟机（QEMU / VFKit + AMDHV）+ 半虚拟化 GPU（`virtio-gpu` + Neptune/DXMT）

- **架构原理**：使用单个 AMDHV VM 启动真实 Linux 6.12+ 内核（分配 8–16 vCPU + 固定 16–24 GiB RAM），内部运行标准 Linux Wine/Proton + 真实内核 `/dev/ntsync` + 真实内核 vDSO；图形通过 `upstream/neptune` 已内置的 `npt_renderer_virtgpu_wine.c` 走 `virtio-gpu` cross-domain 到达宿主 `virglrenderer` → `libdxmt-native.dylib` → RX 6900 XT Metal。
- **核心优势**：
  - **彻底消灭全部 14.54 万/秒系统调用的 VM-Exit**：在完整 Linux VM 内，`SYSCALL` 进入 Guest Ring-0 内核（`LSTAR`），不产生任何 AMD-V VM-Exit！`clock_gettime`（vDSO ~15 ns）、`futex`（内核 ~0.8–1.5 µs）、`ntsync`（内核 ~0.3 µs）、`NtYieldExecution`（~0.8 µs）全部逼近原生 Linux 速度。
  - **单 VM 架构**：根除 `0xfae94005` 并发 VM 槽位耗尽问题；真实 Linux CFS 调度器天然保持线程与 vCPU 亲和性。
- **两大核心短板（决定其不如 Path A2）**：
  1. **EAC 虚拟机检测风险极高（红线问题）**：`eac-probes-digest.md` §0.7 & §4 明确记录，**WSL2（Hyper-V Linux VM）与 ARM HVF Linux VM 均在启动 19 ms 内被 EAC 直接拒杀：`502 / Cannot run under Virtual Machine.`**。Route 2 之所以稳定通过 `301`，核心优势在于 `liblkd` **根本没有模拟 PCI 总线、DMI/SMBIOS、ACPI、虚拟网卡/磁盘或 `kvm-clock`**（`/proc/bus/pci/devices` 与 `/sys/devices/virtual/dmi/id/*` 全部 `ENOENT`）。而完整 Linux VM 必须挂载 `virtio-gpu` (`1af4:1050`)、`virtio-net`、`virtio-fs` 等虚拟 PCI 设备，若要通过 EAC 必须持续做反检测隐藏/内核魔改，陷入与 Epic CDN 更新的猫鼠博弈与封禁风险。
  2. **图形未获代差突破且系统集成大幅倒退**：图形链路仍需经 Neptune 序列化 + `virtio-gpu` + 宿主 DXMT（无法获得 CrossOver 进程内 DXMT 红利），同时丢掉了 `wsd` 提供的原生无边框 Cocoa 窗口、MetalFX Spatial 独立后处理、CoreAudio `VoiceProcessingIO` 麦克风回声消除、原生剪贴板与 APFS 零拷贝按需内存分配（需静态预占 16–24 GiB 物理内存）。
- **现实性能天花板**：**`110 – 135 FPS`**（与 **Path A Tier A2 的 115–145 FPS 几乎重叠**，甚至在高分辨率显示集成上不如 A2 + IOSurface！）。

---

## 第三部分：全路线综合对比与分阶段演进路线图

### 3.1 五大方案全景对比矩阵（9800X3D + RX 6900 XT，VRChat Home 基线）

| 评估维度 | **Route 2 现状** *(基线)* | **Path A — Tier A1** *(短期 Route 2 优化)* | **Path A — Tier A2** *(中期 Route 2 结构跃迁)* | **Path B3** *(Darwin Wine + 进程内 AMDHV EAC)* | **Path C** *(用户态重写 / zpoline / DBI)* | **Path D** *(完整 Linux VM + virtio-gpu)* | *参考锚点：CrossOver / 原生 Windows* |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **预期 VRChat Home 帧率** | 60–69 FPS (`14.5 ms`) | **87–105 FPS** (`9.5–11.5 ms`) | **115–145 FPS** (`6.9–8.7 ms`) | **125–160+ FPS** (`6.2–8.0 ms`) | 不可行 / 低于基线 | 110–135 FPS (`7.4–9.1 ms`) | ~130–170+ FPS (`5.8–7.7 ms`) |
| **占原生单核效率** | ~45%–52% | ~65%–75% | **~80%–90%** | ~90%–98% | N/A | ~78%–88% | 100% |
| **核心瓶颈消除** | — | 消灭 41.5% 时钟 Exit + 管道 futex + 自旋/DR + fence 阻塞 | 消灭热线程池化移交 + XSAVE 减半 + PCIe 拷贝 (+可选直通 DXMT) | 彻底消灭非 EAC 线程全部 VM-Exit 与 Neptune | 撞死于 XNU 与 EAC | 消灭全部 syscall Exit，但仍留 Neptune/virtio | 无虚拟化与 IPC 边界 |
| **EAC 兼容与风控等级** | **极低（已实测 301）** | **极低（0 侵入）** | **极低（0 侵入）** | **极高（易被 CDN 更新击穿）** | **致命（必报 509/210）** | **高（易报 502 VM 拒绝）** | CrossOver 不支持 EAC；Windows 原生支持 |
| **工程复杂度与工期** | 已完成 | **低-中（数天–1 周）** | **中-高（3–6 周）** | **极高（数月+长期维护分支）** | 原理不可行 | **高（内核/QEMU/virtio-gpu）** | — |
| **macOS 体验集成** | 优秀 (`wsd` + MetalFX + AEC) | 优秀 | **极佳（+ IOSurface VRAM）** | 极佳 | 差 | 较差（静态吃内存、失 `wsd`） | 极佳 |
| **综合推荐评级** | 当前基线 | **立即执行（P0）** | **核心突破主线（P1）** | 仅作远期探索研究 | **明确否决** | **不推荐** | 性能对标目标 |

---

### 3.2 分阶段演进路线图：区分“Route 2 立即可得收益”与“结构性突破”

```mermaid
flowchart LR
    P0["当前基线\n60.4–68.9 FPS\n(14.52 ms/帧)"] --> P1["Phase 1: Tier A1 即刻落地 (1–2 周)\n- Ring-3 vDSO (砍 41.5% VM-Exit)\n- LKD 私有 futex 转 ulock (砍管道)\n- 去 XCR0/DR 刷写 & 收敛 PoolEvent 自旋\n- 扩内联(futex miss/rusage/ntsync)\n- NPT_MAX_FRAME_LATENCY=2 + wsd 优化\n目标: 90–105 FPS"]
    P1 --> P2["Phase 2: Tier A2 结构突破 (3–6 周)\n- A2.1 热线程短等直驻 vCPU (破移交墙)\n- A2.2 AMDHV.kext 惰性 FPU/XSAVE\n- A2.3 IOSurface VRAM 零 PCIe 呈递\n- A2.4 fork 惰性 VM 创建 (消 0xfae94005)\n目标: 115–145 FPS"]
    P2 --> P3["Phase 3: 重负载天花板攻坚 (按需)\n- 仅当 50+ 人大房渲染线程/npt-ring 饱和时:\n  AMDHV Hypercall 直通主机 DXMT Thunk\n  (绕过 Neptune 序列化与 render_server)\n目标: 逼近 9800X3D/6900XT 原生极限"]
```

#### Phase 1 — Route 2 立即落地收益（1–2 周，预期 **69 → 90–105 FPS**）
> 对应当前 `amdhv-run` 引擎层与 `liblkd` / Neptune / `wsd` 层的并行优化工作，**零架构重构、零 EAC 风险**：
1. **`src/amdhv-run/` (`LkdLoader.cpp` + `AmdhvEngine.cpp`)**：
   - 上线 Ring-3 vDSO（`AT_SYSINFO_EHDR` + `[vvar]`，利用 `machdep.tsc.nanotime` 与 9800X3D Invariant TSC 实现 `~15 ns` 零 VM-Exit `clock_gettime`/`gettimeofday`/`time`/`getcpu`）。
   - 修复 `FlushRegsToVcpu` 无条件写 `XCR0`/`DR0..DR7` 与 `LoadTls`，增加每 worker 上次 `GuestThread*` 缓存；大幅收敛 `PoolEvent::Wait` 空转次数（释放 0.48 核）。
   - 扩大内联系统调用：`FUTEX_WAIT(_PRIVATE)`/`WAIT_BITSET` 快速失配（`-EAGAIN`）、所有非阻塞 `futex`、`ntsync` 非阻塞释放/置位、以及 `getrusage(RUSAGE_THREAD)`；对 `fork_child` `HV_NO_RESOURCES` 增加退避重试。
2. **`upstream/voile-lkd` (`futex.c`, `mm.c`, `dispatch.c`, `sys.c`, `wsd.m`) 与 `upstream/neptune` / 启动脚本**：
   - 将私有 `futex` 从 `poll`/`write`/`read` 管道彻底切换为 `os_sync_wait_on_address`（`NONE`），栈上分配私有 `fx_entry` 并加无锁空桶检查。
   - `dispatch.c` 避免每次 syscall 拷贝 216 B `OpGetRegs`；`lkd_mm_check_range` 增加每线程 `vma_seq` VMA 缓存；将 `thread_rusage` 缓存挪至 `lkd_task`。
   - `run-wine-x86.sh` / `launch-vrchat-x86.sh` 默认 `NPT_MAX_FRAME_LATENCY=2`；修复 `npt_ring_relax` 退避睡眠与对象查找缓存；实现 DXMT 线程 QoS 提升；缩短 `wsd` `CADisplayLink` 等待延迟；引擎与 LKD 编译选项评估升级至 `-O3 -march=native`（需验证无 UB 回归）。

#### Phase 2 — Route 2 结构性架构突破（3–6 周，预期 **95 → 115–145 FPS**）
> 针对 Phase 1 之后必然浮现的“**剩余 50k+/s 阻塞 futex 的 vCPU 移交税 + `2.34 µs` 硬件 XSAVE 底噪 + 高分辨率 PCIe 纹理拷贝**”三座大山：
1. **A2.1 热线程“短等直驻 vCPU”调度器**：在 `VcpuPool` 中允许空闲充裕（`queued_ == 0`）的 Worker 携带着自己的 `hv_vcpuid_t` 就地执行短超时 `os_sync_wait_on_address_with_timeout`（`200–500 µs`），免去主线程与 Job Workers 间每次短阻塞的 `SyncRegs`/`FlushRegs`/`4 KiB FP` 与跨核迁移；将 `pingpong` 往返压低至 `~4.5–5.5 µs` 级。
2. **A2.2 `AMDHV.kext` 惰性宿主 FPU 重载**：将 AMD-V 单次 VM-Exit 硬件增量从 `2.34 µs` 压缩至 `~1.0–1.3 µs`，全面惠及所有剩余阻塞型系统调用、EPT 缺页与 `wineserver` IPC。
3. **A2.3 交换链升级为 VRAM 驻留 `IOSurface`**：让 `libdxmt-native.dylib` 导出 `IOSurface` 句柄而非 POSIX `shm_open`，`wsd` 直接从 RX 6900 XT 16 GiB GDDR6 显存采样并执行 MetalFX Spatial，消除离散 GPU 在 1440p/4K 高帧率下的 PCIe 带宽与拷贝延迟。
4. **A2.4 惰性 `hv_vm_create()`**：子进程在 `fork_child` 后先不急于抢占 AMDHV VM 槽位，直到真正进入首条指令执行（且与短命 helper 回收协同），彻底根治启动期的 `0xfae94005` 错误。

#### Phase 3 — 重负载场景天花板攻坚（按需启动，面向 50+ 人大房）
- **触发判据**：在 Phase 2 完成后，在 **高人数公开世界（高 DrawCall、大量动态 Avatar/骨骼/粒子）** 下重新采样；只有当实测数据显示 **`T_293964`（Render Thread）或 `virgl_render_server` (`npt-ring-1`) 成为新的单核瓶颈（>60% 单核占用或贡献 >3 ms/帧）** 时，才启动 **AMDHV Hypercall 直通主机 `libdxmt-native.dylib` Thunk**（在 `VRChat.exe` 首次 `D3D11CreateDevice` 后惰性初始化，完全避开 EAC `fork` 风险，利用 1:1 零拷贝内存直接提交命令环，绕开 Neptune 序列化与跨进程转发）。
- 若 Phase 2 在大房仍主要受限于 Unity 主线程 IL2CPP/Udon/骨骼计算（原生 Zen 5 满速已接近理论极值），则无需承担 Phase 3 的维护复杂度。

---

### 3.3 后续性能验证与防退化度量规范

1. **避免外部 `/usr/bin/sample` 期间读取帧率**：如 `upstream/voile-lkd/docs/V1.md:98` 所记，外部采样器每秒挂起所有线程 ~1,000 次，采样期间本身会显著拉低 FPS；帧率对比须采用无外部采样器干预的 `scripts/report-vrchat-fps.py` 配对记录，热点定位才使用 `sample` 或无锁内建 `AMDHV_PROFILE=1` 计数器。
2. **补齐三类必测微基准**：
   - `vdso_bench`：验证 `__vdso_clock_gettime` 相对宿主的单调性、精度误差（< 1 µs）及 Ring-3 延迟（目标 `< 30 ns`）。
   - `pool_bench` 配对对比（`amdhv-run.pre-swarm` vs 新二进制）：重点盯防 `futex_miss`（目标 `12.6 µs → < 3.5 µs`）与 `pingpong`（Phase 1 目标 `< 12 µs`，Phase 2 目标 `< 6 µs`）。
   - **固定视角高/低负载 VRChat 场景复测**（1025×768 75% MetalFX 与 2560×1440 原生两档），同步记录 `Neptune interval avg`、`fence wait avg`、`wsd submit→shown`、以及 `AMDHV_PROFILE=1` 中各类 syscall/s 变化，确保每一次架构改动都能在真实帧时间上闭环验真。
