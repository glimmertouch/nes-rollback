# NES Rollback — C++20 确定性回滚联机引擎（GGPO-Style）

从零基于 Libretro (`fceumm_libretro.so`) 构建一套支持 **60 FPS 实时倒带、单线程 Linux `epoll` UDP 中继、以及 GGPO 风格预测回滚同步** 的 C++20 红白机双人联机引擎。

每一课对应一个独立的 Git 分支，按工程演进递进：

| 分支 | 主题 | 核心内容 |
| :--- | :--- | :--- |
| `lesson-00` | Hello Libretro | `dlopen` 动态挂载 `.so`、5 回调插槽、13.4 KB 快照与 100 帧回滚逐字节确定性验证 |
| `lesson-01` | SDL2 可玩前端 | `LibretroCore` + `SdlFrontend` 解耦组合、XRGB8888 流式纹理、键盘与音频 |
| `lesson-02` | 零堆分配环形快照池 | 64B 缓存行对齐 `StateRingBuffer`、FNV-1a 状态指纹、按住 `R` 键 60 FPS 时光倒流 |
| `lesson-03` | UDP 锁步联机与中继服 | 单线程 Linux `epoll` 非阻塞 UDP 中继服、幂等 `JOIN` 握手、冗余防丢包、时延基线 |
| `lesson-04` | **GGPO 预测回滚引擎** | 解耦式 `RollbackSession`（Last-Input 预测 + 快照回溯 + 静默重演 + 已确认帧 Desync 校验） |

---

## 核心实测对比：Lockstep vs GGPO Rollback

基于真实 90 坦克（`battle_city.nes`）双进程 UDP 压测（固定 `D=2` = 33ms 几乎无感操作延迟，`max_rollback=12`，16 帧历史冗余）：

![Lockstep vs GGPO Rollback](bench/lockstep_vs_rollback.svg)

| 单程时延（RTT = 2×） | Lockstep `D=0` | Lockstep `D=2` | Lockstep `D=4` | **Rollback `D=2`** | 回滚次数 / P99 深度 | 预测命中率 | Desync |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `0 ms` | 60.1 FPS | 60.1 FPS | 60.1 FPS | **60.1 FPS** | `0` / `0` | `100.0%` | **0** |
| `40 ms` (80ms RTT) | 23.4 FPS | 60.1 FPS | 60.1 FPS | **60.1 FPS** | `9` / `1` | `94.9%` | **0** |
| `80 ms` (160ms RTT) | 12.1 FPS | 36.3 FPS | 60.0 FPS | **60.1 FPS** | `9` / `4` | `94.9%` | **0** |
| `100 ms` (200ms RTT) | 9.8 FPS | 29.3 FPS | 48.8 FPS | **60.1 FPS** | `9` / `5` | `94.9%` | **0** |
| `150 ms` (300ms RTT) | 6.6 FPS | 19.7 FPS | 32.8 FPS | **60.1 FPS** | `9` / `8` | `94.9%` | **0** |
| `200 ms` (400ms RTT) | 4.9 FPS | 14.8 FPS | 24.7 FPS | **60.1 FPS** | `9` / `11` | `94.9%` | **0** |

- **80ms 单程延迟（160ms RTT）+ 5% 随机丢包 300 帧压测**：**`60.1 FPS`**、`stalls = 0`、`rollbacks = 23`、`P99 回滚深度 = 4 帧`、预测命中率 **`92.3%`**、**`0 DESYNC`**（P1/P2 最终状态 FNV-1a 指纹逐字节一致）。
- **核心性能基线**：单帧 `retro_run()` ~`0.30 ms`，快照 `13.4 KB`（`serialize ~7 us`，`unserialize ~23 us`），300 帧 64B 对齐环形池总计 `3.94 MB`，热路径零堆分配。

---

## 快速构建与运行

```bash
make                  # 编译 build/nes_rollback 与 build/relay_server，生成 compile_commands.json
make test             # 运行离线 StateRingBuffer 380 帧确定性自测
make test-net         # 运行双进程 UDP 锁步弱网自测
make bench            # 复现 Lockstep vs Rollback 对比实验并生成 SVG 曲线图
```

### 本机三终端双开体验弱网回滚
```bash
# 终端 1：启动带软件弱网模拟的 epoll UDP 中继服（160ms RTT + 5% 丢包）
./build/relay_server --port 9000 --delay-ms 80 --loss-pct 5

# 终端 2：启动 P1 客户端（默认 GGPO 回滚，D=2，--debug 每秒输出 FPS/回滚/校验）
./build/nes_rollback --game tank --sync rollback --server 127.0.0.1:9000 --room 1001 --delay-frames 2 --debug

# 终端 3：启动 P2 客户端（或加 --headless-frames 20000 启用自动巡逻机器人）
./build/nes_rollback --game tank --sync rollback --server 127.0.0.1:9000 --room 1001 --delay-frames 2
```

> 单机游玩：`./build/nes_rollback --game mario`（按住 `R` 键 60 FPS 时光倒流）；同机双人：`./build/nes_rollback --game tank --mode local2p`；需要声音时加 `--audio`。
