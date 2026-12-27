# 移除跨网中继功能（litekvm-pro）

## 决策
用户决定砍掉跨网中继（VPS relay + 中继地址/token 配置），litekvm-pro 聚焦：
1. ✅ 保留：开机自启 + 自动连接已配对设备
2. ✅ 保留：多机共享键鼠（mesh 角色协商 + 布局同步）
3. ❌ 移除：跨网互联（relay/ 目录 + RelayLink 模块 + ProSettingsDialog 中继配置）

relay 代码保留在 git 历史（74f1cb7a4），需要时随时回捞。

## 状态
中继代码已于 `65d5aea00`（`refactor: remove cross-network relay per user decision`）移除，保留在 git 历史（`74f1cb7a4`）供参考。
