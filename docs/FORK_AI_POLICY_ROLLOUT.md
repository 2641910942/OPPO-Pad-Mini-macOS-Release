# 7 个 Fork 子仓 AI 模型质量基线协同接入指南

> 本文档说明如何将主仓 `GuangYiDing/OPPO-Pad-Mini-macOS-Release` 的 **Artificial Analysis Big-3（旗舰 / 次旗舰 + `high` 及以上推理强度）** AI 模型质量基线接入全部 7 个独立 Fork 仓：
> `UniXNU`、`DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal`、`gbl_root_canoe`。

## 设计要点

- **单一真源、零密钥分发**：全部 7 个 Fork 仓**不需要**配置 `ARTIFICIAL_ANALYSIS_API_KEY`，也**不需要**拷贝策略脚本或模型列表。
- **可复用安全工作流**：Fork 仓仅需调用主仓的 `.github/workflows/reusable-ai-model-policy.yml@main`。该工作流仅检出 `GuangYiDing/OPPO-Pad-Mini-macOS-Release@main`（`persist-credentials: false`），**绝不检出** Fork 仓的不可信 PR head 代码，仅通过 GitHub REST API 读取 PR 元数据、改动文件与 commit trailer，并执行 `scripts/check_pr_policy.py --ai-model-only`。
- **包容与公平**：纯人工编写 PR（`是否使用：否`）、纯文档 PR（`docs-only`）以及维护者手动添加的 `policy:exempt` 标签均完全放行。

---

## 步骤 1：在 Fork 仓添加调用工作流

在目标 Fork 仓的 `opd2515`（或默认）分支新增 `.github/workflows/ai-model-policy.yml`（约 20 行，无需配置任何 Secret）：

```yaml
name: AI Model Policy Check

on:
  pull_request_target:
    branches: [opd2515, main]
    types: [opened, edited, synchronize, reopened, labeled, unlabeled, ready_for_review]

permissions:
  contents: read
  issues: write
  pull-requests: write
  statuses: write

concurrency:
  group: ai-model-policy-${{ github.event.pull_request.number }}
  cancel-in-progress: true

jobs:
  policy:
    uses: GuangYiDing/OPPO-Pad-Mini-macOS-Release/.github/workflows/reusable-ai-model-policy.yml@main
```

> 如某个 Fork 仓希望连纯文档 PR 也强制要求 Big-3 `high+` 模型，可在 `jobs.policy` 下追加：
> ```yaml
>     with:
>       enforce_on_docs_only: true
> ```

---

## 步骤 2：在 Fork 仓添加 PR 模板 AI 辅助声明段

在目标 Fork 仓的 `.github/PULL_REQUEST_TEMPLATE.md` 中加入以下声明区块（中英双语均可被 `check_pr_policy.py --ai-model-only` 识别）：

```markdown
## AI 辅助声明 / AI-Assisted Disclosure

<!-- 为保证核心功能质量，非纯文档 AI PR 须使用 Artificial Analysis Big-3（Anthropic / OpenAI / Google）旗舰或次旗舰模型 + high 及以上推理强度；纯人工编写与纯 docs-only PR 不受限制。 -->

- 是否使用：`否 / 是（AI 已遵循主仓 AGENTS.md，我已逐行审阅并独立验证）`
- 若使用，请注明工具与**具体模型名称**（例如：`Claude Code (Claude Opus 5.6)`、`Codex (GPT-6.3 Astra)`、`Antigravity (Gemini 4 Neon)`，不可仅填工具名）：`不适用 / <工具与模型>`
- 若使用，请注明**推理/思考强度 / Reasoning Effort**（非纯文档 PR 要求 `high` 及以上，例如：`high`、`xhigh`、`max`）：`不适用 / <high|xhigh|max>`
```

---

## 步骤 3：配置分支保护与豁免标签

1. 在 Fork 仓 **Settings -> Branches -> Branch protection rules**（针对 `opd2515` 分支）中，将 **`AI Model Policy Check`** 设为 Required status check。
2. 如需紧急回滚或维护者特批例外，在目标 PR 上添加 **`policy:exempt`** 标签即可自动转绿（触发 `labeled` 事件秒级重检）。
3. 机器人会在 PR 下维护单条幂等评论（标记 `<!-- opd2515-ai-model-policy -->`），作者编辑 PR 正文后会自动重检并更新该评论，无需重新推送 commit。

---

## 7 个 Fork 仓上线清单

| Fork 仓库 | 默认开发分支 | `.github/workflows/ai-model-policy.yml` | `.github/PULL_REQUEST_TEMPLATE.md` | Required Check (`AI Model Policy Check`) |
| :--- | :--- | :---: | :---: | :---: |
| `GuangYiDing/UniXNU` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/DarwinBoot` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/RamBlock` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/ArmSmmu4K` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/XnuPrelink` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/AdrenoMetal` | `opd2515` | [ ] | [ ] | [ ] |
| `GuangYiDing/gbl_root_canoe` | `opd2515` | [ ] | [ ] | [ ] |

---

## 运维说明（主仓自动同步 PR 与 `GITHUB_TOKEN` 防递归机制）

- 主仓 `.github/workflows/sync-ai-models.yml` 默认使用 `GITHUB_TOKEN` 在 `chore/sync-aa-ai-models` 分支创建/更新同步 PR。受 GitHub Actions 防递归机制限制，由 `GITHUB_TOKEN` 创建的 PR 不会自动触发 `pull_request` / `pull_request_target` 工作流。
- 同步工作流本身已在推送前执行 `test_sync_ai_model_policy.py` 与 `test_check_pr_policy.py` 安全门禁；如主仓 `main` 分支保护要求自动同步 PR 也挂上 `PR Policy Check` / `PR Gate Summary`，维护者只需在 GitHub UI 中将该同步 PR **Close 后再 Reopen** 一次，或将同步 PR 步骤切换为专用 GitHub App Token / Fine-grained PAT 即可。
