# fcitx5-context-state

> **已归档 / Archived**：本项目的实验阶段已结束，不再维护或更新。代码保留仅供查阅。

在 [niri](https://github.com/YaLTeR/niri) + fcitx5 下按“上下文”记住输入法状态，并在切换回来或下次打开时恢复。支持单个或多个输入法（中文 Rime、日文 Mozc 等）以及英文状态。

fcitx5 自带的 `ShareInputState` 只在程序存活期间有效，程序退出后状态就丢失；本守护进程通过 niri IPC 获取焦点窗口和进程树，通过 fcitx5 的 D-Bus `Controller1` 接口保存/恢复输入法状态。

## 上下文规则

- 普通应用：`app:<app_id>`，持久化。例如 `app:zen`、`app:QQ`。
- 终端窗口（按进程 `/proc/<pid>/exe` 判断，不依赖 `app_id`，因此 `kitty --class omp` 也被识别为 kitty）：
  - 前台进程是 shell（bash/zsh/fish 等）：`win:<窗口 id>:shell`，**只保存在内存**，新终端窗口始终使用默认英文，不写盘。
  - 前台进程是 TUI（如 `omp`、`nvim`）：`term:<终端>:<前台程序>`，持久化，例如 `term:kitty:omp`。这样在 TUI 中切输入法不会污染普通终端窗口，下次重新打开同样的 TUI 也能恢复。
- Layer-shell 浮层（如 Noctalia 的启动器/面板，`keyboard_interactivity=Exclusive`）：`overlay:<namespace>`，只保存在内存，默认英文；关闭浮层后恢复原来的窗口上下文，不会继承打开前的程序状态。
- 每个上下文记住的是**具体的输入法名**（中文 Rime、日文 Mozc 等）或英文/关闭状态，因此同一设备上同时使用多个输入法、多语言时，切换应用会恢复到各自的输入法。

## 依赖

- niri（提供 `NIRI_SOCKET` 与 `niri msg --json event-stream`）
- fcitx5（启用 D-Bus 接口）
- 构建：`gcc`、`pkg-config`、`json-c`、`systemd-libs`

Arch 安装依赖：

```bash
sudo pacman -S gcc pkgconf json-c systemd-libs
```

## 构建与安装

```bash
make
make install
```

`make install` 会把二进制安装到 `~/.local/bin/ime-context-state`（进程名不含 `fcitx5`，避免被 `pkill fcitx5` 误杀），unit 安装到 `~/.config/systemd/user/`，并执行 `systemctl --user enable --now fcitx5-context-state.service`。

不需要修改 fcitx5 的 `ShareInputState`（保持默认 `No` 即可）；守护进程会通过 D-Bus 在当前获得焦点的输入上下文上切换输入法和激活状态，并在焦点变化时立即恢复，避免延迟到打字过程中才切换。

### 输入法配置

配置文件位于 `~/.config/fcitx5-context-state/config`（遵循 `XDG_CONFIG_HOME`；`make install` 在文件不存在时从 `config.example` 生成），格式：

```ini
# 默认的非英文输入法（中文、日文、韩文等均可）
active_im=rime

# 英文/关闭输入法状态使用的输入法名
en_im=keyboard-us
```

- `active_im`：默认的非英文输入法名，例如中文用 `rime`，日文用 `mozc`，其他中/日/韩输入法同理。Mozc 是日语输入法，不是中文输入法。它只是**默认值**：在某个应用里切到别的输入法后，该应用会记住具体输入法（如 `mozc`），不会再被 `active_im` 覆盖。
- `en_im`：英文/关闭状态使用的输入法名，通常是 `keyboard-us`；如果设备用其他英文布局（如 `keyboard-gb`），改成对应的名字。
- 两项都可以省略；`en_im` 省略时为 `keyboard-us`。`active_im` 省略或注释掉时，守护进程会自动从 `~/.config/fcitx5/profile` 的 `[Groups/0]` 里读取 `DefaultIM`，如果它是键盘布局则取第一个非 `keyboard-*` 输入法；因此把仓库/配置同步到另一台使用不同输入法的设备上，通常不需要手动改配置。
- 旧配置键 `zh_im` 仍然兼容，等价于 `active_im`（名称仅因历史原因保留）。
- 修改后守护进程会在约 0.5 秒内自动重新加载并应用到当前窗口，无需重启服务；如果 fcitx5 profile 里的默认输入法变了而 `active_im` 未设置，也会自动跟着更新。
- 配置文件按设备独立或随 dotfiles 分发都可以；`make install` 不会覆盖已有配置。

#### 强制某个应用使用固定输入法

有些程序（典型如使用 XWayland/Wine 的游戏）会把 `Shift` 当游戏按键，而 fcitx5 的单按 Shift 切换中英文会因此不断切换输入法，导致退出时留下的状态不是想要的英文。可以在配置中用 `force_im.<目标>=<状态>` 锁定某个上下文：

```ini
# 按 niri app_id 锁定：绝区零始终英文
force_im.steam_app_zenlesszonezero=en
# 也可以按完整上下文键（终端 TUI）或输入法名：
#force_im.term:kitty:omp=active
#force_im.QQ=mozc
```

- 目标可以是 niri 的 `app_id`（如 `steam_app_zenlesszonezero`）、完整上下文键（如 `term:kitty:omp`），或省略 `app:` 前缀的 app 上下文。
- 状态可以是 `en`、`active`、具体输入法名（如 `mozc`），或带 `+en` 的 Rime 英文模式（如 `rime+en`）。
- 命中锁定规则后，任何切换（包括游戏里按 Shift）都会在约 100ms 内被还原为该状态，并且不会写入 `state.json`；修改或删除规则后约 0.5 秒自动生效。

#### Rime 内部中/英文模式

如果希望 Shift 的中英切换由 Rime 自己处理（而不是 fcitx5 切换到 `keyboard-us`），可以：

1. 在 `~/.config/fcitx5/config` 里不要绑定 `[Hotkey/AltTriggerKeys]` 的 Shift（注释或删除 `0=Shift+Shift_L`、`1=Shift+Shift_R`）；
2. 在 Rime 的自定义配置里把左右 Shift 都交给 `ascii_composer`，例如：
   ```yaml
   patch:
     ascii_composer/switch_key:
       Shift_L: inline_ascii
       Shift_R: inline_ascii
   ```

守护进程会通过 fcitx5-rime 的 D-Bus 接口（`/rime` 的 `IsAsciiMode` / `SetAsciiMode`）跟踪并恢复 Rime 自身的英文模式：

- Rime 中文模式保存为 `active`（或显式 `rime`）；
- Rime 英文模式保存为 `<rime输入法名>+en`，例如 `rime+en`；
- 切回该上下文时会把 fcitx5 切到 Rime 并恢复 Rime 的 `ascii_mode`；切换到 `keyboard-us` 等其他输入法仍然保存为 `en` 或其他具体输入法名。
- 使用 `set_ascii_mode` / `unset_ascii_mode` 等其他 Rime 配置时同样有效，只要最终是 Rime 的 `ascii_mode` 状态变化。

#### 同时使用多个输入法/语言

不需要在配置文件里列出所有输入法，只要它们已加入 `~/.config/fcitx5/profile`（在 fcitx5 配置工具里启用）：

- 例如默认 `active_im=rime`（中文），在某个应用里通过 fcitx5 切换到 `mozc`（日文）后，守护进程会把这个上下文保存为 `mozc`；切走再切回、退出重开该应用都会恢复 `mozc`。
- 没有手动切过输入法的应用保存为 `active`，跟随 `active_im` 的当前值；以后修改或自动检测出的默认输入法变化时，这些应用会自动跟着变，而已经单独指定了其他输入法的应用保持不变。
- 需要显式固定某个应用使用默认之外的输入法（例如默认是 Mozc、某应用想用 Rime），直接在那个应用里切到 Rime 即可，它会保存为具体输入法名。
- 在终端 TUI 中同理，例如 `term:kitty:omp` 可以记住 `rime` 或 `mozc`。

## 使用

```bash
# 查看当前焦点窗口的上下文
ime-context-state context

# 查看指定窗口的上下文
ime-context-state context <window_id>

# 查看当前配置（active_im/en_im）、fcitx5 当前输入法和已保存上下文
ime-context-state status

# 服务管理
systemctl --user status fcitx5-context-state
systemctl --user restart fcitx5-context-state
```

状态保存在 `~/.local/state/fcitx5-context-state/state.json`（遵循 `XDG_STATE_HOME`，权限 0600），格式：

```json
{
  "version": 2,
  "contexts": {
    "app:zen": "active",
    "app:some-japanese-app": "mozc",
    "term:kitty:omp": "en"
  }
}
```

状态值含义：

- `"active"`：使用默认输入法（配置/自动检测出的 `active_im`），默认配置变化时会跟着变。
- `"en"`：英文/关闭状态（使用 `en_im`）。
- 其他字符串（如 `"rime"`、`"mozc"`）：该上下文固定使用的具体 fcitx5 输入法名。
- `"<输入法名>+en"`（如 `"rime+en"`）：使用该输入法并开启其英文/ASCII 模式；目前用于 Rime 的 `ascii_mode`。

旧版 `version: 1` 的 `"zh"` 值加载时自动迁移为 `"active"`，`"en"` 保持为 `"en"`；布尔值兼容。状态文件在不同设备之间格式兼容。

### 跨设备使用

本项目是单文件 C 程序（`main.c`，依赖 `libsystemd` 和 `json-c`），运行环境要求 Linux + niri + fcitx5。换设备时注意：

- 依赖包名因发行版而异；Arch 上为 `gcc pkgconf json-c systemd-libs`，Debian/Ubuntu 上对应 `build-essential pkg-config libjson-c-dev libsystemd-dev`。
- 路径遵循 `XDG_CONFIG_HOME` / `XDG_STATE_HOME`，默认分别是 `~/.config` 和 `~/.local/state`。
- `active_im`/`en_im` 以及状态文件中记录的 `mozc`、`rime` 等具体输入法名必须是目标设备 `~/.config/fcitx5/profile` 中真实存在的输入法；省略 `active_im` 时会自动检测该设备的默认非英文输入法。跨设备同步状态时如果某台设备没有某个输入法，该上下文的恢复会失败并保留当前输入法，不会覆盖状态。
- 终端识别内置了常见终端列表；换到其他终端程序（如自定义包装器）时，可能需要把其 `.desktop` 对应的可执行文件名补充到 `terminal_apps`。
- 重新构建安装：`make && make install`；服务由 systemd 用户单元管理，重启服务会立即读取新配置。

同一个 `app_id` 的普通应用窗口共享状态；tmux/screen 等终端复用器会被整体识别为一个 TUI 进程，不会细分到 pane。焦点切换与 fcitx5 的状态同步存在短暂时序，守护进程会在轮询中纠正。在浮层里手动切换到某个输入法会在本次会话内记住；重启守护进程后浮层恢复默认英文。
