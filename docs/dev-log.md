# SDBus 开发关键日志

一条主线：**先抽象问题本质 → 对照领域 SOTA → 再做协议特化**。
本文只记精髓——权衡时拒绝了什么、凭什么这么做、踩过的坑教会了什么。
行文按主题，不按时间；实施细节见 spec 02，测试操作见 testing.md。

---

## 一、权衡点（每条 = 一个决策 + 被拒绝的选项 + 为什么）

### T1. 总线跑的是"状态"，不是"事件" —— 我们不是 pub/sub
表面需求是"数据总线"，本质是**多读者总取最新一致版本**（遥测/显示/SOC
估算都要"现在的值"）。pub/sub 语义（每个变更都送达）对 BMS 是负担：
掉线重连、慢消费者回压、事件排序，全是无关复杂度。
**单写多读版本化快照**一步消掉全部。

### T2. pin + refcnt，拒绝 seqlock —— C11 下裸读是 UB
seqlock 零开销诱人，但读者对"正在被写的 buffer"裸读在 C11 内存模型下
严格说是 UB（内核 seqlock 靠编译器豁免，用户态没有这待遇）。
选显式 pin（三重校验：front 指针 + epoch + state），把"撕裂"从
概率问题变成**结构上不可能**。这是 Core 的立身之本。

### T3. lazy 域级拷贝，commit 只补 dirty 域 —— last_dirty 一箭双雕
拒绝 v0 全量拷贝（整镜像 memcpy）。每帧只更新 10% 域的典型 BMS 负载下，
`last_dirty` 位图既驱动 commit 补拷，又作为**按域新鲜度元数据**随读接口
暴露——储能场景"这个值多久没更新了"是硬需求，免费拿到。

### T4. 池 3+H 可配置，fail-fast 拒绝阻塞 —— 确定性 > 吞吐
嵌入式语义里"commit 等一等"是灾难（写者是采样实时线程）。
池尽返回 E_BUSY，且**先选候选后发布**保证 E_BUSY 零副作用。
下界 3 不是拍的：front + back + 回收槽，缺一必死锁在轮转里。

### T5. 点名 register 期打包，拒绝运行期查找表
gen_binding 是构建期工具；运行期一张哈希表都是浪费热点路径。
char blob + 指针表直接进域对象，destroy 同生命周期，运行期零查找成本。

### T6. 可观测 > 更聪明的回收器 —— RocksDB 快照年龄监控的启示
所有"句柄钉版本"的系统都会得"忘放句柄 → 回收停滞"病。RocksDB 的答案
不是更强的回收器，是让病**可观测**：`pinned_gap = front_seq − min(被pin seq)`
单调增长 = 泄漏信号。实现近零成本——被 pin 的 buffer 本来就不会被选 back，
seq 天然冻结。

### T7. 通用回收库全部不适用 —— 负结论同样值钱
liburcu / ck_epoch / folly hazptr / percpu-refcount 逐个盘过：
它们解决的是"任意线程写 + 无界池"，我们是单写者 + 定长池——
**问题本身不存在**。这条写下来是为了省掉未来"要不要换掉 refcnt"的
无谓纠结。

### T8. 尾部元数据用 memcpy 助手，拒绝指针双关 —— 免费的正确性
`data[]` 尾部的 dseq/last_update_ts（uint64_t 数组）曾用
`SDBUF_DSEQ` 宏强转 `uint64_t*` 直读直写。对齐从不是问题
（META_OFF 补齐 + 分配契约保证恒 8 对齐），问题是 **C11 严格别名**：
`uint8_t` 对象经 `uint64_t` lvalue 访问是 UB，优化器有权把值区
字节写与元数据 64 位写**重排**——炸点是数据错序而非 SIGBUS，
且当前 gcc -O2 恰好没爆不等于承诺安全（换版本/改内联即触发，
`ds[i]` 读被提出循环就是一例）。实测证伪"memcpy 更慢"：
长度为编译期常量 8 时折叠成单条 64 位访存，与双关的 `movq`
**逐汇编字节相同**，栈帧不变。拒绝的等价替代：库级
`-fno-strict-aliasing`（全局放弃优化，杀鸡牛刀）与 union 双关
（GNU 扩展，非 C11 可移植写法）。教训：**对齐风险看硬件，
别名风险看优化器——两条独立轴线，别混为一谈**。

### T9. 控制面并发补课：lookup 配对 + 单向 SC 栅栏封 SB 窗口

> 历史方案：后续改为单向生命周期，移除了 re-freeze、`q_refs`、
> `pub_gen` 及此处的控制面 SC 栅栏；现行契约见 spec 02 §7a。

追加审计发现两处"任意线程"契约漏洞：① `sdbus_lookup_domain`
只挡 DEAD —— 读者在 RUN 合法调用期间，构建线程 deactivate→freeze
的 `nametab_build` 会 free+realloc slots，在飞 probe = UAF；
② `pub_gen` 是普通 u32，poll 读者越过入口 state 检查后与 freeze
的 `pub_gen++` 正式竞争（后果被 pin 内复核兜底，但同 seq 先例应
升格原子）。修复与数据面 §7a 同型：lookup 走 `q_refs++(rlx)→
复核 state(acq)` 配对，freeze 侧 `state→BUILD→drain q_refs`；
**第一版把 `nt->slots` 判空留在圈外被 TSan 当场抓住**——共享
字段读取必须全部进保护圈。深挖再发现家族性隐患：这套"计数器+
状态字"Dekker 配对在 TSO 硬件上有 store-buffering 窗口（store
BUILD 滞留写缓冲期间 drain 读到过期 0），**既有 pin 协议同病**。
解法是 deactivate/destroy 加单向 SC 栅栏（内核 smp_mb 同型用法，
单向即有效），冷路径一次 mfence/dmb，读者热路径零开销。教训：
**"任意线程"契约要逐 API 对着 freeze 生命周期找窗口；Dekker
配对配 SB 窗口成对出现，栅栏要落在新旧协议全体公共的上游**。

---

## 二、亮点（设计精髓 & 真实发现）

### L1. 并发协议骨架与 LMDB 同构 —— 但属"独立收敛"而非搬运
LMDB 双 meta 页乒乓（txnid ≙ seq/epoch，水位线回收 ≙ refcnt 扫描）
十几年生产验证了**发布骨架**的正确性。差异在版本粒度：它页级 COW
结构共享（读路径遍历页树），我们整镜像轮转（读路径一段 memcpy）——
取舍由读形态决定，没有高下。

### L2. TSan 逼出来的两个协议修正（本项目最硬核的产出）
1. **读者存在"验证 front 有效 → refcnt++"窗口** → 候选扫描必须排除
   front，否则写者覆写正在被读的 buffer。
2. **候选的 refcnt 读必须 acquire**：relaxed 读到 0 不与读者的 release
   递减建立 HB 边，TSan 如实报竞争。
两条修正的推论正是 T4 的池下界 3。

### L3. epoch 杀 ABA + §7a Dekker 配对
buffer 复用靠 epoch 单调递增让"指针没变但内容换了一代"可检测；
deactivate 与在飞读者靠 state(rel)→refcnt(acq) 对读者 refcnt++(rlx)→
state(acq) 的配对保证 destroy 前排空。

### L4. seqcount_latch —— L3 旁路读协议的现成答案
内核双槽按 seq 奇偶选、读者 never-retry 的技巧，是未来 mmap 跨进程
读的零重试协议候选。调研时的意外收获，记入 RTDB 预研。

### L5. iceoryx chunk-header 式分层自校验
validate 按 bus→域→布局→名→池逐层核对。BMS 现场没有 gdb，
"handle 被踩坏能定位到哪一层坏"是实打实的排障价值。

---

## 三、踩坑点（现象 → 根因 → 教训）

### K1. ASan × 高熵 ASLR：DEADLYSIGNAL 刷屏挂死 —— 而且是概率性的
**现象**：ctest 全量跑莫名 Terminated，重跑又过；单独跑 p3 无限刷
`DEADLYSIGNAL`。**根因**：内核 6.x 高熵 ASLR（mmap_rnd_bits≥28）下
ASan 预留 shadow memory 概率性失败 → 运行时自身段错误 → 信号处理器
再踩坏映射 → 无限自噬。**与被测代码无关**。
**教训**：不可复现 ≠ 偶现，可能是概率触发。"重跑就过"差点让真凶
溜掉。本机一律 `setarch $(uname -m) -R` 包住。

### K2. gcc-9 缺 libtsan_preinit.o —— TSan 整条走 clang 独立脚本
Ubuntu 20.04 打包缺陷，CMake 又不支持按 target 换编译器。
教训：工具链缺陷绕行要趁早固化成脚本，别在 CMake 里硬凹。

### K3. 断言过时比断言缺失更阴险
T3 原本断言"被 pin 的 buffer 是唯一空槽"——池下界提到 3 之后这个
前提就没了。**用例必须跟着契约走**，契约变了老用例不是"仍然通过"，
而是"通过了也没意义"。

### K4. 白盒踩踏前先核对 n_domains
踩 `domains[1].magic` 但库里只注册了 1 个域——踩的是越界槽位，
断言"检测到损坏"纯属无意义通过的另一种形态。

### K5. validate 分层也要有状态机意识
BUILD 态校验 value_size 直接误报——布局是 freeze 才定稿的。
自校验的不变量集合必须按实例状态分层，不是一张静态清单。

### K6. 垃圾 handle 的契约边界到底在哪
库只契约"可读但 magic 错 → E_INVAL"；裸 `0x1234` 崩是页保护的事，
不是库的事。测试用 static junk 数组表达这个边界，别拿野指针自嗨。

### K7. 静默吞返回值 = 假阴性工厂
P1 时代码不 CHECK write 返回值，`SDBUS_E_INVAL` 失败照跑照过。
从此约定：数据面 API 调用**每个返回值都必须 CHECK**。

---

### K8（P4）. 状态机守卫先于语义守卫，测试必须想着检查顺序
"静态装配后 freeze 应被拒"先撞上 E_NOTBUILD（RUN 态）而不是
static_layout 的 E_INVAL——函数内检查的排列顺序即断言的期望值。
要验 static_layout 守卫，得先 deactivate 回 BUILD 再调。

---

### P4 权衡：布局算法双实现，golden 互钉（T19）
compute_layout 有两份实现（builder.c 动态现算 / gen_binding.py
生成期预计算），逐字段漂移只能靠测试钉死：同一份点表，busA 走
freeze、busB 装生成表，region 四字段+data_size+每点 type+点名逐一
相等。生成器 bug 在构建期暴露，不流到 BMS 现场。等价性**不是**
freeze_static 的运行期契约——运行期只做安全底线（不重叠不越界），
把"生成对了没有"从运行期成本里抠掉。

### K9（P4 收口）. 静态模式的体积收益别在宿主机 demo 上想当然
gc-sections 实测：register 族/freeze[compute_layout] 确实被裁
（符号消失），但静态版 text/data 反而 +420/+128B —— schema 表
（含指针 → .data.rel.ro）+ freeze_static 校验代码就是差额。
静态模式的真实卖点不是 code size，是 MCU 语义：表全 const 落
flash（RAM=0）、构建期零 malloc、freeze O(1)。量 code size 前
先问自己测的是什么。

### 亮点（RTDB 原型)：Core 数据面跨进程原样成立，零改动
examples/rtdb_proto：bus/池/名字表全部落 MAP_SHARED 段（plat_alloc
覆盖 = 共享段 bump 分配器），fork 后一写一读 300 拍，T1 同款金丝雀
无撕裂、单调、LSan 无痛。Core 一行没改 —— 这是三个早期设计的红利
兑现：① 原子面窄到 u32/void*（锁自由，无 libatomic 进程本地锁）；
② 数据面零 mutex/tls；③ 全部分配走plat 钩子。spec 02 §13-1 的
"外部内存来源"钩子可行性就此拿到实证。注：fork 形态（同址继承），
无关进程 shm_open 挂接是 RTDB 产品层的事。

### K10. "零改动"到底证明了什么 —— 诚实的实证边界
原型 300 拍全绿后很容易顺手写出"Core 零改动跨进程成立"。但 fork
是同址继承，恰好掩盖了指针绝对性（front/domains/池 buffer 全是
绝对虚拟地址，无关进程挂接就全废）；对端 crash（refcnt 永不归零
→ 池泄漏 + destroy 断言炸）也没测。实证结论必须按形态写死：
"协议层（原子序/pin/epoch/Dekker）跨进程成立"，fork 之外的
手术点单独列（spec 02 §13-1 已改为 a/b 两条）。写"零改动"前
先问：换一种合法接法还成立吗？

### K10 实测（rtdb_crash 用例，ctest 第 10 项）
对端持快照 `_exit` 后：父进程 50 commit 照常成功（pool_n=4 泄
1 剩 3，轮转照活），stats.pinned 持续可观测 —— 行为契约清晰：
crash 泄的是容量不是正确性，destroy 契约（无人持有）由调用方
保证，对端死亡检测/回收归 RTDB 服务层。

### 杂项收口（诚实清单驱动）
- gen_binding YAML 路径实测：PyYAML 可用时 .yaml 输入产物与
  JSON 版**逐字节一致**（diff 验证），非"应该兼容"。
- `SDBUS_PLAT=mcu` host 等价构建：整库零警告、ctest 10/10
  （注：plat_mcu.c 目前是占位单元，原子层仍走 C11 stdatomic；
  真正交叉验证需 `sudo apt install qemu-user
  gcc-aarch64-linux-gnu` 后 `CC=aarch64-linux-gnu-gcc
  cmake -DSDBUS_PLAT=mcu` + qemu-aarch64 跑 ctest，本机无工具链
  未做）。
- README.md 补上（定位/构建/矩阵/边界诚实声明）。
- p2 在全量 ctest 偶发一次 abort（单跑全绿 ×5）—— 与 K1 的
  ASan×ASLR 概率挂死同款环境噪声，非代码回归。

### K11（qemu 交叉）. fork 双进程测试的启动竞态，宿主机时序掩盖
ARM 交叉 + qemu-user 跑 rtdb_proto 首跑即失败（reader 首校验读到
全 0），宿主机从未失败。根因不是 qemu 也不是 Core：reader fork 后
立刻校验，writer 首拍尚未 commit——宿主机 fork 子进程恰好起步慢，
竞态被时序掩盖；qemu 换了调度时序当场抖出来。修法按语义走：发布
前读到空版本（k=0 首次）是订阅者合法起始态 → 重试；首拍之后回 0
才是失败。教训：**fork 型双进程测试"没失败过"≠"无竞态"，换一种
时序（qemu/多核/调度器）再跑一遍才算测过**。

### 真 ARM64 交叉 + qemu 验证（2026-12-01）
- `cmake/toolchain-aarch64.cmake`：aarch64-linux-gnu-gcc 9.4 +
  `CMAKE_CROSSCOMPILING_EMULATOR=qemu-aarch64-static`（ctest 直跑）。
- 零警告整库构建；`ASAN_OPTIONS=detect_leaks=0`（LSan 与 gdb 同款
  不工作，qemu 下 ptrace 语义）下 ctest **10/10 ×4 连跑**。
- SDBUS_PLAT=mcu 形态编译进 ARM 二进制（plat_mcu 占位 + C11
  stdatomic 降级路径未触发，宿主等价验证结论补上真机交叉数据点）。

### 开源改造（上 GitHub，2026-12-01）
- CI（.github/workflows/ci.yml）双 job：x86-64 gcc（ASan/UBSan target 走
  setarch -R + TSan 脚本 + 宿主等价 mcu 形态）、AArch64 交叉 + qemu-user
  （复刻 build-arm 流程，含 LSan-off 环境）——全部是本地已验证流程的
  原样复刻，无新验证欠账。注意 runner gcc 版本（13+）与本地 gcc-9 不同，
  新告警只有非致命风险（无 -Werror）。
- README.md 重写为英文（新增 toolchain/flavor 表、语言互链）；中文版
  原样迁到 README.zh-CN.md；spec/dev-log 保持中文（英文版已标注）。
- LICENSE=MIT（"The SDBus Authors"）；.gitignore 补 build*/。
- git init（main）首提交 703f423，40 文件，构建产物零混入。

---

*P0–P4 + RTDB fork 原型完成（ctest 10/10：p0/p1/p2/p2_tsan/p3/p4/
p4s/example/rtdb_proto/rtdb_crash）。诚实清单收口：spec 02 §13-1
手术点 a/b（指针绝对性 / 对端崩溃）、YAML 路径字节级验证、MCU
构建形态 host 等价验证、README。ARM64 交叉 + qemu-user 验证完成
（10/10 ×4，含 fork 竞态修复 K11）；交叉入口：
`cmake -S . -B build-arm -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake -DSDBUS_PLAT=mcu`。
RTDB 产品化（shm_open 挂接、布局协商、crash 恢复协议）属下游。*
