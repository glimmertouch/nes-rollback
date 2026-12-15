# NES Rollback — C++20 确定性回滚网络引擎（按 Git 分支递进）

从零基于 Libretro (`fceumm_libretro.so`) 构建一套可玩、可倒带、可弱网回滚同步的红白机联机引擎。每一课对应一个独立的 Git 分支，后一课在前一课的分支上增量演进。

## 分支路线图
| 分支 | 主题 | 核心内容 |
| :--- | :--- | :--- |
| `lesson-00` | Hello Libretro | `dlopen` 挂载 `.so`、5 回调插槽、13.4 KB 快照与 100 帧回滚确定性验证 |
| `lesson-01` | SDL2 可玩前端 | `LibretroCore` + `SdlFrontend` 平级组合、XRGB8888 渲染、键盘与音频 |
| `lesson-02` | 零堆分配环形快照池 | 64B 对齐 `StateRingBuffer`、FNV-1a 状态指纹、按住 `R` 键 60 FPS 时光倒流 |
| `lesson-03` | UDP 锁步联机 | Linux `epoll` 非阻塞 UDP 匹配/中继服务端、8 帧冗余抗丢包、三模式客户端与时延基线 |
| `lesson-04` | GGPO 预测回滚引擎（进行中） | 输入预测 + 快照回溯 + 静默快进重演 + 锁步 vs 回滚弱网对比 |

## 常用命令
```bash
git checkout lesson-02   # 切换到任意课程分支（main 指向当前最新完成分支）
make                     # 编译 build/nes_rollback 并刷新 build/compile_commands.json
make run                 # 运行当前分支程序
make test                # 运行当前分支无窗口自测（lesson-02 及以后）
```

## 目录说明
```text
├── src/                        # 当前分支全部 C++20 源码
├── third_party/libretro/       # 抽离出的 libretro.h 与 fceumm_libretro.so
├── assets/roms/                # test.nes（自建合法测试卡带）及本地自备 .nes（已 gitignore）
├── Makefile                    # 统一构建与 compile_commands.json 生成
└── .clangd / .vscode/          # WSL clangd 零红线配置
```
