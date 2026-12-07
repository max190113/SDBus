# simple — 单进程裸用示例

`simple.c` 是 spec 02 §11（P3 交付）的配套示例：一个进程内，从建库到销毁
走完 SDBus 的典型 **BMS 采样回路**，并额外演示"设定值下发 → 设备执行 →
实测值回灌"的双域闭环。

## 演示内容

1. **构建期（schema 声明）**
   - `sdbus_create`（`pool_n=4`）→ `sdbus_register_domain("cellpack")` →
     `sdbus_register_points`（`cell_volt` U16 / `cell_temp` I16 / `soc` U16）→
     `sdbus_freeze`（布局定版，`seq=0` 全零版本发布）。
2. **数据面：10 拍采样**
   - 每拍 `sdbus_write_frame` + `sdbus_commit`，单写者整帧发布。
3. **快照（借用语义）**
   - `sdbus_snapshot_ref` pin 住 tick 10 的版本，继续推进 10 拍后
     `sdbus_snapshot_read` —— 读到的永远是取快照那一刻的数据，跨拍不撕裂；
     `sdbus_read` 则读实时最新版（tick 20）做对照。
4. **观测接口**
   - `sdbus_get_stats`（commits / front_seq / free / pinned_gap）、
     `sdbus_dump`（布局与池状态全景）、`sdbus_validate`（一致性校验）。
5. **writeback 闭环（`writeback_demo`）**
   - 两个域：`desired`（下发）与 `measured`（回灌），同一条串行写路径；
   - 设备适配器用 `sdbus_sub_init`（只订阅 `desired` 域）+ `sdbus_poll_view`
     收变更，回调返回后才做"设备 I/O"；
   - 未 commit 时对订阅者不可见；`measured` 的回灌不会再次触发下发
     （防回环）；UI 侧用全兴趣订阅 + `sdbus_poll_copy` 从同一个版本
     一次拷出双域值（desired/measured 同屏显示）。

## 构建与运行

```bash
cmake -S . -B build && cmake --build build -j
./build/sdbus_example
# 或走 ctest：
ctest --test-dir build -R '^example$' -V

# 独立工程形态（自带 CMakeLists.txt，直接对准 example 目录配置）：
cmake -S examples/simple -B /tmp/b-simple && cmake --build /tmp/b-simple -j
ctest --test-dir /tmp/b-simple
```

预期尾部输出：

```text
example: OK
```

## API 覆盖

包含 `<sdbus/sdbus_ext.h>`（核心 API + 订阅/观测扩展）：`create /
register_domain / register_points / freeze / write_frame / commit /
snapshot_ref / snapshot_read / snapshot_unref / read / sub_init /
poll_view / poll_copy / get_stats / dump / validate / destroy`。
