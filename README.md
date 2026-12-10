# Civic list filter

A DLL plugin for [Stellaris Launcher](https://github.com/Yidhar/stellaris-launcher) that fixes the
civics (国民理念) screen used when creating an empire.

## What it does

* **Selected-civics list is capped.** Vanilla lets the selected list grow until it fills the whole
  panel, which squeezes the available list down to a thin strip and leaves a black band at the
  bottom. This plugin caps the selected list (default 150 px = 5 rows) and gives the rest of the
  space to the available list.
* **Available list keeps its height.** Two small in-place patches in the layout code keep the
  available list from being shrunk by 30 px for every civic you pick.
* **Duplicate hiding (optional).** Civics you already picked can be hidden from the available list.

Everything happens inside the game process; no game file is modified and nothing is uploaded.

## Install

Through the launcher's Plugins page (it reads the index at
`https://raw.githubusercontent.com/Yidhar/stellaris-plugins/main/plugins.jsonl`), or:

```
stl plugin get civic-list-filter
```

## Settings

`config\civic_list_filter.ini` is created on first install (from `defaults\`). Restart the game
after changing it.

## Compatibility

Built for the Stellaris 4.6.1 build whose `stellaris.exe` PE timestamp is `0x6B07CC2B`. The plugin
finds code addresses inside `stellaris.exe`, so it is only loaded into the builds listed in
`game.exe_timestamps` in `stl-plugin.json`. A new game build needs a new release.

## Build

```
cl /nologo /LD /O2 /MT /EHsc /W3 /utf-8 src\fix_v42.cpp /Fe:civic_list_filter.dll /Fo:fix_v42.obj
```

## Layout addresses (4.6.1, PE 0x6B07CC2B)

| Address | Original | Patch |
|---|---|---|
| `0x1EE0624` | `lea eax,[r14+r12]` + `add eax,ebp` | cave: `y = 150 + r12 + ebp` |
| `0x1EE0704`/`0x1EE06FE` | `test edi,edi` / `sub edi,edx` | cave: `edi = min(edi,150)` then the original test/sub |

`edi` is the accumulated height of the selected list (the loop at `0x1EE06D0` adds 30 per row);
`0x1EE0704` computes the available list's height as `[rsp+0xA8] - edi - ebp`.

Both caves must be allocated **within ±2 GB of the patched site** (`E9 rel32` range) — see
`VirtualAlloc` loop in the source.

## License

MIT.
## 注意事项（v1.0.2 起）

- 本插件只动**界面尺寸/过滤**，不写游戏数据；出错时优先怀疑窗口结构（`+0x88/+0x260/+0x26C`）而不是数值。
- `exe_timestamps` 必须包含当前 build，否则 stl 浏览页会提示"made for ..."。
- 布局地址是按 `customize_species_editors.gui` 里的控件名找的，**游戏改 UI 就要重新核对控件名**，不要只对偏移。
- 已装目录里保留的 `.bak` 是历史版本对照，发布包不要带。

## 下次游戏更新时的适配指引

1. `stl status` 确认新 `exe build`；变了就重找 `customize_species_editors.gui` 相关控件与窗口结构偏移。
2. 改完进游戏实测：**创建帝国界面**里选中列表高度受控（默认 5 行）、可选列表底部不再出现黑带、已选国策被过滤掉。
3. 版本号自增并把新 build 加进 `game.exe_timestamps`，再发 release（浏览页索引由仓库 workflow 自动重建）。
