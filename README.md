# DDNet Multiworld Server

这是基于 [DDNet](https://github.com/ddnet/ddnet) 服务端实现的单进程多世界版本。

多个世界共用同一个服务器 IP、UDP 端口、客户端连接池和玩家 ID 空间，但每个本地世界拥有独立的 `CGameContext`、地图运行状态和实体。原版 DDNet 客户端可以直接连接，玩家切换本地世界时仍使用正常的 DDNet 地图加载流程。

## 主要特性

- 主世界 ID 固定为 `0`。
- 一个服务端进程内可以创建多个完全隔离的本地世界。
- 不同世界可以使用不同地图。
- 多个世界使用同一地图时共享静态地图解析结果，但开关、门、碰撞副本、实体等动态状态互相隔离。
- 玩家 ID 在整个服务器内统一分配，不会按世界重复。
- 服务器信息中的玩家数是所有世界的总人数。
- 普通公屏聊天和游戏实体不会跨世界。
- 可配置跨世界私聊、全服公屏和跨世界 spectator 信息。
- kick、spectate 等管理投票对整个服务器生效。
- 玩家断线后在指定时间内重连，可以返回离开前的世界。
- 无玩家且没有待重连玩家的世界会自动休眠。
- 支持查看每个世界的 Tick、Snap 和配置切换性能统计。
- 支持创建重定向入口，点击后将客户端重定向到同一 IP 的其他端口。
- 相同地图的多个世界共用同一套 rank 数据。

## 编译

先获取子模块：

```powershell
git submodule update --init --recursive
```

生成并编译 Release 服务端：

```powershell
cmake -S . -B build
cmake --build build --config Release --target game-server --parallel
```

Windows 多配置生成器通常会把服务端输出到：

```text
build/Release/DDNet-Server.exe
```

## 基础配置

以下内容可以放入服务端启动时加载的配置文件中：

```cfg
sv_name "DDNet Multiworld"
sv_port 8303
sv_map "coverage"
sv_max_clients 64

# 在投票菜单中显示世界列表和调试操作。
sv_world_debug 1

# 把其他世界的玩家显示为 spectator。
sv_world_show_spectators 1

# 允许跨世界私聊。
sv_world_allow_cross_whisper 1

# 允许使用 /global。
sv_world_allow_global_chat 1

# 断线后保留原世界的秒数。
sv_world_reconnect_timeout 300
```

世界是运行时对象，不会自动持久化。需要在每次启动时自动创建的世界，应把对应的 `world_add`、`world_addredirect` 和设置指令写进启动配置文件。

## 创建本地世界

```text
world_add ?[world id] ?[map] ?[max players]
```

世界 ID 可以填写，但不是必须填写：

- 第一个参数是整数时，将它作为指定的世界 ID。
- 第一个参数不是整数时，将它作为地图名，并自动选择世界 ID。
- 没有指定 ID 时，服务端会从 `1` 开始选择当前最小的可用 ID。
- 省略地图时使用主世界当前加载的地图。

示例：

```cfg
# 自动选择 ID，使用主世界地图和服务器默认人数上限。
world_add

# 自动选择 ID。
world_add "coverage" 16

# 明确创建 world 7。
world_add 7 "Kobra 4" 32
```

如果需要指定 ID、使用主世界地图并单独设置人数上限，可以把地图参数写成空字符串：

```cfg
world_add 7 "" 16
```

## 创建重定向世界

```text
world_addredirect [port] [world id] [display name]
```

示例：

```cfg
world_addredirect 8304 10 "Another Server"
```

投票菜单中会显示：

```text
[WORLD 10] Another Server -> :8304 [REDIRECT]
```

玩家点击 ENTER、输入 `/world_join 10`，或者被 RCON 使用 `world_moveplayer` 移入该入口时，服务端会执行：

```cpp
Server()->RedirectClient(ClientId, 8304);
```

重定向世界的规则：

- 端口必须在 `1` 到 `65535` 之间。
- 世界 ID 必须大于 `0` 且尚未被使用。
- 它不创建 `CGameContext`、不加载地图，也不参与 Tick 和 Snap。
- 它只保存显示名称和目标端口。
- 目标端口必须已经有另一个可连接的服务端。
- 不支持 DDNet redirect 协议的旧客户端会被断开，并收到目标端口提示。
- 重定向世界可以使用 `world_remove [id]` 删除。

## RCON 世界指令

所有多世界 RCON 指令均以 `world_` 开头。

| 指令 | 作用 |
| --- | --- |
| `world_add ?[world id] ?[map] ?[max players]` | 创建本地世界；省略 ID 时使用最小可用 ID |
| `world_addredirect [port] [world id] [display name]` | 使用指定 ID 创建重定向入口 |
| `world_remove [world id] ?[force]` | 删除世界 |
| `world_list` | 列出全部世界 |
| `world_info [world id]` | 查看一个世界的详细信息 |
| `world_moveplayer [player id] [world id]` | 移动玩家；目标为重定向世界时执行 redirect |
| `world_setmap [world id] [map]` | 更换并重新加载非主本地世界的地图 |
| `world_setmaxplayers [world id] [max players]` | 修改本地世界人数上限 |
| `world_setallowinvite [world id] [0/1]` | 是否允许普通玩家邀请其他玩家进入该世界 |
| `world_setallowjoin [world id] [0/1]` | 是否允许普通玩家通过 chat 指令直接进入该世界 |
| `world_spectateplayer [player id] ?[delay minutes]` | 将任意世界中的玩家移到 spectator |
| `world_invite [player id] ?[world id]` | 由 RCON 邀请玩家进入指定世界；省略世界时使用执行者当前世界 |
| `worldstats ?[world id]` | 输出世界性能统计 |

新世界默认允许普通玩家邀请和直接加入。

关闭 `allowinvite` 或 `allowjoin` 只限制普通玩家的 chat 操作，不影响：

- RCON 的 `world_invite`、`world_moveplayer` 和 `world_join`。
- 投票菜单中的 ENTER 操作。
- 断线重连恢复。

`world_list` 和 `world_info` 会显示 `allow_invite`、`allow_direct_join`、休眠状态、地图、人数或重定向端口等信息。

## 玩家 Chat 指令

| 指令 | 作用 |
| --- | --- |
| `/world_join [world id]` | 尝试直接进入本地世界或重定向入口 |
| `/worldinvite [player name or id]` | 邀请玩家进入自己当前的本地世界 |
| `/worldinvite accept` | 接受尚未过期的世界邀请 |
| `/worldinvite decline` | 拒绝世界邀请 |
| `/worldstats ?[world id]` | 查看当前世界或指定世界的性能 |
| `/global [text]` | 向所有世界发送公屏消息 |

邀请有效期为 60 秒。目标世界不存在、人数已满、禁止普通玩家邀请或邀请已经过期时，玩家会收到 chat feedback。

## 投票菜单

设置：

```cfg
sv_world_debug 1
```

开启后，投票菜单顶部会显示所有本地世界和重定向入口。每个玩家可以点击世界行展开或收起操作。

本地世界的展开项：

```text
- [ENTER WORLD N]
- [RELOAD WORLD N]
- [DELETE WORLD N]
```

重定向世界的展开项：

```text
- [ENTER WORLD N]
- [DELETE WORLD N]
```

ENTER 对普通玩家可用。RELOAD 和 DELETE 会在执行时检查玩家是否已通过 RCON 认证；未认证时不会执行，并发送 chat feedback。

主世界 `0` 不能正常删除。`world_remove 0 1` 仅用于调试破坏行为，并且只有在 `sv_world_debug 1` 时才会真正释放主世界的 `CGameContext`。

## 世界隔离规则

### 玩家和实体

- 玩家只能存在于一个本地世界。
- Character、projectile、laser、pickup、door 等运行时实体属于创建它们的世界。
- 实体不会被 Snap 给其他世界，也不会在其他世界造成伤害。
- 玩家切换世界时，旧世界中的玩家关联状态会被清理，然后通过正常地图握手进入目标世界。

### 地图

- 不同地图拥有各自的地图解析结果和运行状态。
- 相同地图可以共享只读的静态 `IMap` 数据，减少重复加载成本。
- `CCollision`、switch、door 和其他动态游戏状态不会直接共享。
- 在世界 `0` 中触发开关后再创建相同地图的世界，新世界从地图原始状态开始，不复制世界 `0` 当前的开关状态。
- 更换或 reload 一个本地世界时，只有该世界中的客户端收到 `MAP_CHANGE`。
- world `0` 换图时，子世界的 `CGameContext`、实体、玩家连接和地图代次保持不变，不会跟随 reload。
- 存在未换图的子世界时，主世界换图不会重置共享的 engine Tick，避免破坏子世界中的实体计时。

### 聊天

- 普通公屏只发送给同一世界。
- `/global` 发送给所有世界，可由 `sv_world_allow_global_chat` 控制。
- 私聊默认允许跨世界，可由 `sv_world_allow_cross_whisper` 控制。
- 玩家切换世界时，旧世界显示 `moved to world <id>`，新世界显示 `entered world <id>`；不会伪装成退出并重新加入服务器。
- 禁止跨世界私聊时，发送者会收到目标玩家所在世界和不可发送的 feedback。

### Spectator 信息

```cfg
sv_world_show_spectators 1
```

默认开启。开启后，其他世界的玩家会以远程 spectator roster 的形式显示，从而继续使用全服统一的玩家 ID，并保持原版 DDNet 客户端的玩家列表体验。关闭后不会向客户端发送其他世界的虚拟 spectator 信息。

## 断线重连与 timeout

```cfg
sv_world_reconnect_timeout 300
```

玩家正常离开后，服务端会暂时记录其世界：

- 在超时前重连：尝试返回离开前的世界。
- 超时后重连：返回主世界 `0` 并收到 feedback。
- 原世界已删除或已满：返回主世界 `0` 并收到 feedback。
- 设置为 `0`：不保留离开前的子世界。

`/timeout` 的玩家恢复会在所有本地世界中查找，不要求调用者已经位于被恢复玩家所在的世界，也不会因此重新加载整个世界地图。

## 休眠和性能统计

没有玩家、没有有效待重连玩家且没有活动投票的本地世界会自动休眠。休眠世界不执行常规 Tick、Snap 和 antibot 世界扫描，投票菜单及 `world_info` 会显示其状态。

Antibot ABI 的 `CAntibotRoundData` 只有一个 `m_Map`。服务端会以 world 0 为基础，把实际有连接的其他本地世界静态碰撞图拼成彼此隔离的虚拟 atlas，并将各世界角色坐标平移到对应区域。因此玩家 ID 仍然全服共用，但不同地图的角色不会被 Antibot 使用 world 0 的碰撞图解释；从未激活的空子世界不会占用 atlas 空间。

使用：

```text
/worldstats
/worldstats 2
worldstats 2
```

可以查看：

- 当前 Tick 耗时。
- 平均 Tick 耗时。
- P95/P99 Tick 耗时。
- 最大 Tick 耗时。
- 玩家数。
- 实体数。
- Snap 当前、平均、P95/P99 和最大耗时。
- 世界配置切换当前、平均、P95/P99 和最大耗时。

重定向世界没有 Tick、Snap 和实体统计，只显示名称及端口。

## Rank

使用内置 SQLite 记录 rank：

```cfg
sv_use_sql 0
sv_sqlite_file "ddnet-server.sqlite"
sv_sql_servername "MW"
sv_save_worse_scores 1
```

这些设置基本与 DDNet 默认值一致。不要把 `sv_sqlite_file` 设置为空，否则不会注册 SQLite rank 数据库。

注意：

- 练习模式中的完成不计 rank。
- `/rescue` 等使队伍进入练习状态的操作会使本次完成不计 rank。
- `sv_min_team_size` 只影响 team rank。
- 相同地图名的多个世界使用同一份 rank。
- 不同地图按地图名分别记录。

## 完整启动配置示例

```cfg
sv_name "DDNet Multiworld"
sv_port 8303
sv_map "coverage"
sv_max_clients 64
sv_register 0

sv_world_debug 1
sv_world_show_spectators 1
sv_world_allow_cross_whisper 1
sv_world_allow_global_chat 1
sv_world_reconnect_timeout 300

sv_use_sql 0
sv_sqlite_file "ddnet-server.sqlite"
sv_sql_servername "MW"

# 自动创建 world 1。
world_add "coverage" 16
world_setallowinvite 1 1
world_setallowjoin 1 1

# 自动创建 world 2。
world_add "Kobra 4" 32
world_setallowinvite 2 0
world_setallowjoin 2 0

# 显式创建 redirect world 10。
world_addredirect 8304 10 "Another Server"
```

## 与原版 DDNet 的关系

该项目保留 DDNet 服务端协议和主要游戏体验，多世界逻辑集中在服务端路由层。客户端不需要安装专用 mod。

上游项目：

- https://github.com/ddnet/ddnet

许可证见仓库根目录的 `license.txt`。
