# fcitx5-context-state

在 [niri](https://github.com/YaLTeR/niri) + fcitx5 下按“上下文”记住中文/英文输入状态，并在切换回来或下次打开时恢复。

fcitx5 自带的 `ShareInputState` 只在程序存活期间有效，程序退出后状态就丢失；本守护进程通过 niri IPC 获取焦点窗口和进程树，通过 fcitx5 的 D-Bus `Controller1` 接口保存/恢复输入法状态。

## 上下文规则

- 普通应用：`app:<app_id>`，持久化。例如 `app:zen`、`app:QQ`。
- 终端窗口（按进程 `/proc/<pid>/exe` 判断，不依赖 `app_id`，因此 `kitty --class omp` 也被识别为 kitty）：
  - 前台进程是 shell（bash/zsh/fish 等）：`win:<窗口 id>:shell`，**只保存在内存**，新终端窗口始终使用默认英文，不写盘。
  - 前台进程是 TUI（如 `omp`、`nvim`）：`term:<终端>:<前台程序>`，持久化，例如 `term:kitty:omp`。这样在 TUI 中切中文不会污染普通终端窗口，下次重新打开同样的 TUI 也能恢复中文。
- Layer-shell 浮层（如 Noctalia 的启动器/面板，`keyboard_interactivity=Exclusive`）：`overlay:<namespace>`，只保存在内存，默认英文；关闭浮层后恢复原来的窗口上下文，不会继承打开前的程序状态。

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

配置文件位于 `~/.config/fcitx5-context-state/config`（`make install` 在文件不存在时从 `config.example` 生成），格式：

```ini
zh_im=rime
en_im=keyboard-us
```

- `zh_im`：中文上下文使用的输入法名，例如换成 `mozc`（需要已加入 `~/.config/fcitx5/profile`）。
- `en_im`：英文上下文使用的输入法名，通常保持 `keyboard-us`。
- 修改后守护进程会在约 0.5 秒内自动重新加载并应用到当前窗口，无需重启服务。
- 配置只区分“中文/英文”两种状态，不区分多个中文输入法；若同时使用 Rime 和 Mozc，需要把 `zh_im` 设为想默认使用的那一个。

## 使用

```bash
# 查看当前焦点窗口的上下文
ime-context-state context

# 查看指定窗口的上下文
ime-context-state context <window_id>

# 查看当前配置（zh_im/en_im）、fcitx5 状态和已保存上下文
ime-context-state status

# 服务管理
systemctl --user status fcitx5-context-state
systemctl --user restart fcitx5-context-state
```

状态保存在 `~/.local/state/fcitx5-context-state/state.json`（权限 0600），格式：

```json
{
  "version": 1,
  "contexts": {
    "app:zen": "zh",
    "term:kitty:omp": "zh"
  }
}
```

同一个 `app_id` 的普通应用窗口共享状态；tmux/screen 等终端复用器会被整体识别为一个 TUI 进程，不会细分到 pane。焦点切换与 fcitx5 的状态同步存在短暂时序，守护进程会在轮询中纠正。在浮层里手动切到中文会在本次会话内记住；重启守护进程后浮层恢复默认英文。
