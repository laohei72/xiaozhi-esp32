# 提醒系统阶段性里程碑（2026-11）

## 里程碑结论

**阶段状态：核心提醒闭环已完成并通过 ESP32-S3 实机验证。**

本阶段将提醒回应会话、任务状态表达、完成/稍后处理、历史列表过滤和多任务排队行为固化为一个可追溯的阶段成果。后续开发应以本文件记录的行为作为基线，不应随意改变已经验证的状态语义和服务器会话关闭策略。

- 仓库：`laohei72/xiaozhi-esp32`
- 分支：`feature/reminder-ding-response`
- 本里程碑代码基线：`d78db3ed8c18da1e6f28cb647bd9cee82a930545`
- 前置策略 A 提交：`6f8972a58a353a35f03598ec53e44669d03d93a5`
- 列表过滤与历史参数提交：`fffb1f2cf89a62beb41778d7c3c78c9120b2fa7d`
- pending/due 完成能力提交：`1f951f6c0ac06e245704704d0cc489f5fc37b55a`
- 状态文本与工具语义提交：`d78db3ed8c18da1e6f28cb647bd9cee82a930545`

## 一、已实现并固化的行为

### 1. 提醒播报后的回应会话

提醒 TTS 播放完成后，任务进入 `awaiting_response`，设备进入回应监听流程。用户可以通过语音处理提醒，也可以在回应期间正常提出其他问题。

回应会话期间：
- 用户明确表示完成时，调用 `self.reminders.respond` 的 `complete`。
- 用户明确表示稍后处理时，调用 `snooze`（仅适用于 `awaiting_response` / `paused`）。
- 用户明确要求取消或删除提醒时，调用 `cancel`。
- 用户说天气、学校、作业等与提醒无关的内容，不应被推断为完成或稍后处理；提醒保持原状态。

### 2. 服务器 goodbye 的策略 A

服务器在静默超时后发送 MQTT goodbye，代表当前提醒回应窗口结束。设备收到匹配当前会话的 goodbye 时：
- 将当前 `awaiting_response` 提醒转为 `paused`；
- 不增加 retry_count；
- 不设置自动重播时间；
- 不自动重新播报；
- 关闭当前音频通道；
- 用户下次主动唤醒后，可以通过提醒列表查看并主动处理暂停任务。

这一策略尊重服务器自身的静默超时和告别机制，不强行延长或对抗服务器会话。

实现顺序已验证为：收到 goodbye → 暂停提醒 → 关闭音频通道 → 回到 idle。此前实机日志还验证了暂停任务没有在随后被自动重播，并可通过 list 查询、respond 完成。

### 3. 提醒列表状态语义

`self.reminders.list` 为每项任务提供 `state_text`，并保留 `state_description`。模型解释提醒时应优先依据状态字段，不把不同状态混为“已完成”。

| 状态 | 对用户的含义 |
|---|---|
| `pending` | 未到期，等待提醒时间 |
| `due` | 已到期但尚未播报，等待设备空闲后播放 |
| `playing` | 正在播报 |
| `awaiting_response` | 已经播报，正在等待用户回应确认 |
| `paused` | 已经播报，但回应会话结束，暂停等待用户处理 |
| `completed` | 已完成 |
| `cancelled` | 已取消 |

关键区分：
- `pending` / `due`：尚未播报。
- `awaiting_response` / `paused`：已经播报，仍需用户处理。
- `completed`：已完成。
- `cancelled`：已取消，且不进入普通提醒列表。

### 4. 列表默认过滤与历史查询

`self.reminders.list` 增加布尔参数 `include_completed`：
- 默认 `false`：过滤 `completed` 和 `cancelled`，只返回仍需关注的提醒。
- 显式 `true`：包含已完成提醒，用于查询历史。
- `cancelled` 始终排除。
- 返回的 `count` 与实际过滤后的 `tasks` 数量一致。

### 5. respond 支持尚未播报的任务完成

`self.reminders.respond` 的 `complete` 现在允许处理：
- `pending`
- `due`
- `awaiting_response`
- `paused`

其中：
- 一次性提醒完成后进入 `completed`。
- 周期提醒完成当前一次后，按既有周期规则计算下一次触发并回到 `pending`，不会因此删除整个周期任务。
- `snooze` 仍只允许 `awaiting_response` / `paused`。
- `playing` 等其他状态不允许被该接口直接完成。
- 对 `awaiting_response` 保留回应会话 owner 检查。

## 二、实机验证记录

以下结论基于 ESP32-S3 烧录后的串口日志和语音交互记录。

### A. 状态文本准确性

设备回答“我现在还有什么提醒”时，四条提醒分别被解释为：
1. “已经播报过了，等处理”——对应 `paused`；
2. “正在等你回应”——对应 `awaiting_response`；
3. “还没播报”——对应 `due`；
4. “5分钟后提醒”——对应 `pending`。

结论：`state_text` 已生效，模型能区分尚未播报与已经播报但仍待处理的任务。

### B. pending 完成路径

实机交互中，用户表示“我马上就去喝水写字”后：
- 提醒 57（当时为 `pending`）记录为 `Reminder 57 explicitly completed`；
- 提醒 59（当时为 `awaiting_response`）记录为 `Reminder 59 explicitly completed`。

结论：`respond(complete)` 对 `pending` 的实机路径已通过，不再因状态不匹配而退化调用 `cancel`。同一轮也验证了 awaiting_response 的完成路径。

说明：代码层已放开 `due` 的 complete 状态限制；本次提供的日志明确展示了 due 的状态识别，但没有单独展示一条对 due 状态执行 complete 的日志。后续如需补充边界测试，可单独验证该状态的直接完成路径。

### C. 多任务排队

提醒 58 处于 `awaiting_response` 时，提醒 59 到期，但设备没有立即播报。提醒 58 完成并回到 idle 后，提醒 59 才开始播报。

结论：设备忙碌期间到期的其他提醒会等待，不会打断当前回应，也不会互相覆盖。

### D. 无关对话不改变提醒状态

提醒 58 等待回应期间，用户提出天气、学校、作业等无关问题。设备正常处理其他对话，提醒 58 仍保持 `awaiting_response`，直到用户明确完成。

结论：普通对话不会被误判为提醒完成或稍后处理；回应等待状态不会因为用户持续交谈而被错误清除。

本次日志中没有发生服务器 goodbye，因为用户持续发起对话，服务器静默超时条件没有满足。这是正常现象，不代表 goodbye 暂停路径失效。

### E. completed 过滤

默认 list 返回 4 条仍需关注的任务，没有混入此前大量已完成任务。

结论：默认过滤 `completed` 的行为已通过实机验证。

### F. goodbye 暂停路径（此前实机验证）

此前实机日志已明确出现：
`Reminder 48 paused after server goodbye`

随后确认：
- 暂停任务仍能通过 list 查询；
- 用户主动处理前没有自动重播；
- 可以通过 respond 完成暂停任务。

结论：策略 A 已单独实机验证。本次新日志中的“用户持续交谈、没有 goodbye”是另一条不同路径，两者并不矛盾。

## 三、代码提交组成

| 提交 | 内容 |
|---|---|
| `6f8972a` | 增加 MQTT server goodbye 回调；goodbye 时暂停等待回应的提醒；实现策略 A |
| `fffb1f2` | list 默认过滤 completed；增加 include_completed 历史查询参数；增加状态说明 |
| `1f951f6` | respond(complete) 扩展支持 pending / due，同时保持 snooze 状态限制 |
| `d78db3e` | 增加 state_text；完善 list/respond 工具描述，明确状态与使用边界 |

## 四、当前阶段验收结论

**已通过实机验证：**
- 提醒播报后进入回应监听；
- 用户明确完成提醒；
- pending 提醒通过 respond 完成；
- awaiting_response 提醒通过 respond 完成；
- goodbye 后暂停且不自动重播（此前实机验证）；
- paused 提醒可查询、可处理；
- list 默认过滤 completed；
- state_text 对 pending / due / awaiting_response / paused 的区分；
- 多任务到期排队；
- 无关对话不改变提醒状态。

**代码已实现，但本轮日志尚未单独覆盖：**
- 对 `due` 状态直接调用 `respond(complete)` 的独立实机用例；
- `include_completed=true` 显式查询历史的独立实机用例；
- 周期提醒通过 respond 完成本次后继续生成下一周期的独立实机用例。

以上属于补充覆盖项，不影响本阶段已经验证的核心闭环结论。

## 五、后续开发基线

后续版本应在此基线上继续，不回退或擅自改变以下既定行为：
1. 服务器 goodbye 表示回应窗口结束，等待回应任务转为 paused，不自动重播。
2. 无关对话不改变提醒任务状态。
3. 多任务在设备忙碌时排队，设备空闲后再播报。
4. 默认提醒列表只显示仍需关注的任务；历史通过 `include_completed=true` 查询。
5. 状态解释以 `state_text` 为准，明确区分未播报、已播报待处理和已完成。
6. `respond` 的 complete 与 snooze 适用状态不同，不得为了方便而放宽 snooze 条件。
7. 不改变已验证的 ESP-IDF 构建、应用分区直接烧录流程和现有设备配置，除非后续任务确有必要。

本文件是阶段验收记录，不代表所有后续增强都已完成，也不把尚未单独覆盖的边界用例写成已通过。
