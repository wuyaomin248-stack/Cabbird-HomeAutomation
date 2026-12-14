# HomeAutomation · 家园自动化

面向《蓝色星原：旅谣》的非官方 Cabbird 插件源码，整合农田、牧场、石磨、熔炉／加工台制作和家园订单交付。当前本地源码版本：`1.3.0+local.plans.1`；此本地改进版本尚未发布到 GitHub，公开最新 Release 仍为 `v1.2.0-crafting.5`。

> 本仓库提供源码与 Windows x64 预编译插件包。截图是用户提供的改版前界面参考图，不代表当前版本的实机截图。

![改版前的家园自动化制作界面参考图](assets/home-automation-before-redesign.png)

## 先下载使用

1. [Releases](https://github.com/wuyaomin248-stack/Cabbird-HomeAutomation/releases/latest) 当前提供旧版 `1.2.0-crafting.5`。本地开发版 `1.3.0+local.plans.1` 请使用 Cabbird 源码的 `.build\windows-vs2022\package\HomeAutomation\`，本轮未发布新的 GitHub Release。
2. 确认目标目录有 `HomeAutomation` 文件夹；不要只复制 DLL。
3. 退出游戏，把整个 `HomeAutomation` 文件夹复制到 `Cabbird\plugins\HomeAutomation\`。系统询问覆盖时选择覆盖文件；不要删除 `Cabbird\config\plugins\cabbird.home-automation\` 下的个人设置。
4. 启动 Cabbird 和游戏，在 Cabbird 的插件管理页启用 **Home Automation**，打开插件窗口。
5. 在 **制作** 页选“熔炉与加工台”或“石磨”；在 **家园订单** 页检查库存，需要补货时用对应材料旁的制作按钮跳回匹配配方。

详细图文步骤见 [`docs/使用教程.md`](docs/使用教程.md)。

## 功能流程

- **制作：** 选择建筑 → 搜索并选择配方 → 选择替代材料 → 设置数量或点 MAX → 查看库存／消耗 → 开始生产，或加入可保存的多建筑生产计划 → 按库存与队列容量分批执行 → 查看队列并领取产物。
- **订单：** 刷新订单 → 对照所需材料与库存 → 缺料时跳到匹配的制作配方 → 完成生产并领取 → 回订单页确认材料 → 交付。
- 交付按钮仅在订单仍未完成且库存满足时启用。提交结果不明时先刷新订单确认状态，不会自动重复提交。
- 农田可选保留原作物、指定库存种子或选库存最多种子；单次播种只占用一块空地，自动补种沿用原种子优先策略；牧场和石磨保留原有功能与设置。
- 生产计划可保存多建筑目标、保留材料库存；每批下单必须匹配新队列记录才扣减目标，确认超时暂停，支持停止与重跑；计划领取可单独开关。自动领取制作产物默认关闭。

## 从源码构建

普通使用者优先下载预编译包。自己构建时需要 Windows x64、Visual Studio 2022 C++ 工具链、Windows SDK、CMake，以及 Cabbird v1.5.1 源码：

1. 获取 [Cabbird v1.5.1](https://github.com/CabbirdAP/Cabbird/tree/v1.5.1) 源码并解压。
2. 把本仓库的 `HomeAutomation` 目录复制到该源码的 `plugins\HomeAutomation\`，覆盖同名插件文件。
3. 在 Developer PowerShell for VS 2022 中进入 Cabbird 源码根目录，执行：

```powershell
cmake --preset windows-vs2022
cmake --build .build/windows-vs2022 --config RelWithDebInfo --target HomeAutomation
```

4. 构建包位于 `.build\windows-vs2022\package\HomeAutomation\`；把整个目录复制为运行目录下的 `Cabbird\plugins\HomeAutomation\`。

## 验证与已知问题

本地 `1.3.0+local.plans.1` 目标构建通过；68 项生产算法回归与 152 项面板调度／UI 边界回归通过；`cabbird-plugin validate` 通过。DLL 为 x64，唯一导出 `CabbirdPluginEntryV1`，TLS 目录为空，SHA256 `e1d6eba28df21025100d890f6690b1da07398c68027d3012cc3dfaa2bb4bc272`。180 个源码引用的本地化键与简繁 198 键目录、占位符及服务声明检查通过。安装已更新；真实补种、生产计划、领取和订单交付仍需逐项实机确认。

尚待实机逐项操作：真实制作下单、刷新订单、缺料快捷跳转、完成后领取、实际订单交付及奖励到账；客户端区域和更新版本也需分别验证。完整清单见 [`docs/已知问题.md`](docs/已知问题.md)。

## 免责声明与来源

本项目不是《蓝色星原：旅谣》或 Cabbird 上游官方产品，不代表游戏开发商、发行商或 Cabbird 上游。插件会调用游戏提供的家园功能请求，结果由游戏客户端／服务端决定；游戏更新、客户端差异、网络与账号状态都可能导致行为变化。软件按“现状”提供，不承诺无故障、奖励到账或账号处置结果。使用者需自行判断是否符合适用规则。详见 [`免责声明.md`](免责声明.md) 和 [`NOTICE.md`](NOTICE.md)。

插件代码按 **AGPL-3.0-only** 发布，见 [`LICENSE`](LICENSE)。游戏名称、美术和截图中游戏画面归其各自权利人所有。
