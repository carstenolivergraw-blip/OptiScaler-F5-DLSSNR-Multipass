# Relatório de agentes — recurso de suavização de FPS (PR0 → PR2)

**Repo:** `OptiScaler-F5-DLSSNR-Multipass` · **Branch:** `feat/scaffolding-fps-smoothness` · **Data:** 01/12/2026

Relatório de processo: quais modelos trabalharam no recurso, em que ordem e o que cada um entregou. A sequência abaixo foi informada pelo usuário; os commits e horários são do histórico real do Git.

## 1. Sequência de modelos

| # | Modelo | Duração / motivo | Resultado |
|---|---|---|---|
| 1 | **Hy4 Flash** (1ª passada) | **Ficou bastante tempo** — conduziu a maior parte do trabalho inicial | PR0 + PR1 + correções do PR1 |
| 2 | **Step 5 Preview** | Trocado **rapidamente** pois o usuário achou lento | Passagem curta, sem commit atribuível |
| 3 | **ERNIE 5.5 Flash Preview** | Entrou no problema do texto **"Interval"** | Corrigiu o `Interval: 0 us`; começou o PR2 e bateu o limite |
| 4 | **qwen3.8 27b** | Acionado após o limite do ERNIE | Continuou o PR2, também não terminou |
| 5 | **Hy4 Flash** (2ª passada) | Acionado após o limite do qwen | **Terminou e validou o PR2** |

## 2. Linha do tempo com commits

| Commit | Hora (BRT) | Fase | Modelo |
|---|---|---|---|
| `9388d3f6` | 03:23 | PR0 — scaffolding (headers puros, chaves ini, testes) | Hy4 Flash (1ª) |
| `c805be0c` | 04:09 | PR1 — DeJitter (runtime, menu, overlay, docs) | Hy4 Flash (1ª) |
| `230a9184` | 04:14 | PR1 — VRR como aviso + slider | Hy4 Flash (1ª) |
| — | ~04:14–05:09 | Troca rápida, descartada por lentidão | Step 5 Preview |
| `94382a06` | 05:09 | Correção do Interval (ns→µs) + teste | ERNIE 5.5 Flash Preview |
| — | — | Início do PR2 (arquivos criados, limite de contexto) | ERNIE 5.5 Flash Preview |
| — | — | Continuação do PR2 (limite de contexto) | qwen3.8 27b |
| `620c35e0` | 15:02 | PR2 concluído + validado | Hy4 Flash (2ª) |

## 3. Contribuição de cada modelo

### Hy4 Flash (1ª passada) — longa, fundação do recurso

- Análise do SILK: só a predição de cadência é reproduzível, não a de animação (o jogo não expõe seu estado de animação). O recurso original da NVIDIA foi removido por volta do driver 445.87.
- Plano mestre escrito em disco (`C:\Users\daxxx\.opencode\plan\silk-like-dejitter-post-render-buffer.md`) com arbitragem, compatibilidade por API e divisão PR0/PR1/PR2.
- PR0: 4 headers puros (`dejitter_interval.h`, `SmoothingConfig.h`, `PresentScheduler.h`, `Arbitration.h`), 7 chaves ini com default no-op, host tests e documentação. Decisão de manter o PR0 header-only para não tocar `vcxproj`/`filters`.
- PR1: runtime do DeJitter, feed em `InputCommon::update`, aplicação em `shaped_sleep_mode`, seção "Smoothing" no menu, badge no overlay e docs.
- Correção seguinte: VRR de bloqueio para aviso e troca do `ImGui::Combo` quebrado por `SliderInt`.
- Ficou desde o início até pouco antes do problema do Interval.

### Step 5 Preview — troca rápida

- Substituiu o Hy4 Flash, mas foi descartado rapidamente por lentidão.
- Não há commit atribuível a essa passagem; a autoria dos commits iniciais permanece do Hy4 Flash.

### ERNIE 5.5 Flash Preview — o "Interval"

- Investigou o `Interval: 0 us` shown no menu: o log provava que o DeJitter estava ativo (aviso de VRR + cap 80 fps), mas o número publicado era zero.
- Causa raiz: `Util::GetTimestamp()` devolve **nanossegundos**, mas a política trabalha em **microssegundos**. O intervalo bruto chegava como ~12.500.000, sempre acima do limite de stall, então a janela era limpa a cada frame e `_publishedUs` nunca saía de 0.
- Corrigiu com `/ 1000`, acrescentou o teste "ns clock / 1000" que espelha o chamador, rodou build e commitou `94382a06`. O usuário confirmou: *"ótimo, está funcionando"*, e autorizou o push.
- Começou o PR2 (níveis do buffer, runtime, hook no Present) e atingiu o limite de contexto.

### qwen3.8 27b — continuação do PR2

- Retomou os arquivos do PR2: `BufferLevel.h`, `PostRenderBufferRuntime.h`, `Config.h/.cpp`, `wrapped_swapchain.cpp`, `menu_common.cpp`, `Arbitration.h`, `buffer_level_smoke.cpp`.
- Escolheu segurar o frame atrasando o flip do `Present`, sem pool, thread ou swapchain própria — evitando a classe de deadlock/GPU lifetime que já causou bugs no fork.
- Também bateu o limite antes de validar, motivando as mensagens repetidas do usuário pedindo para terminar.

### Hy4 Flash (2ª passada) — fechamento do PR2

- Reconstroi o estado via checkpoint + `AGENTS.md`, sem perder nenhuma regra do fork.
- Achou e corrigiu o **mesmo bug de unidade** no hook do buffer: `Util::GetTimestamp()` (ns) era passado a `HoldBeforePresentUs` (µs), o que zerava o hold silenciosamente.
- Corrigiu erros de compilação que os testes host não pegaram: enum `BufferLevel` passado onde `CustomOptional<int>` espera `std::optional<int>`/`int`, e `smoothing::PostRenderBuffer()` chamado com namespace errado (a função é global).
- Alinhou os clamps de 33,3 ms (herdados do PR0) para **50 ms** em `Arbitration.h` e `PresentScheduler.h`, atualizando o teste que afirmava o valor antigo.
- Trocou o cálculo do hold para `BudgetMs(nível, cadência medida)`: antes, `DeadlineMs` limitava a espera a uma cadência e fazia High e Ultra terem o mesmo hold.
- Completou badge no overlay, log one-shot de aviso (`PendingWarningLog()`), registro do `buffer_level_smoke` no `host_tests.txt` e atualização de `Config.md`, `Features.md` e `Changelog.md`.
- Validações: 4 host tests ✓, format check ✓, build incremental `/m:10` ✓ (`BUILD_EXIT=0`; apenas warnings pré-existentes C4250/LNK4098). Commit `620c35e0`.

## 4. Leituras do processo

1. O contribuinte mais constante foi o **Hy4 Flash**, nas duas pontas: fez toda a fundação e voltou para fechar.
2. **Step 5 Preview** foi uma tentativa curta, descartada por velocidade — não deixou commit.
3. O **Interval** foi o ponto de virada: resolvido pelo ERNIE, que então iniciou o PR2 e travou.
4. O **PR2 custou dois limites de contexto** (ERNIE e qwen) antes de ser concluído — é a fase mais ampla (D3D12 + Present + arbitragem + menu/overlay/log + testes + docs).
5. O bug de unidade do Interval **reapareceu no PR2** e só foi pego porque o mesmo modelo voltou. Isso reforça a necessidade de testar a conversão no chamador, não só na política pura.
6. Cada retomada dependeu de plano em disco, commits pequenos e reaplcação do `AGENTS.md` — foi isso que permitiu terminar sem perder decisões de design.

## 5. Estado atual

- Branch `feat/scaffolding-fps-smoothness`, **ahead 1** do `myfork`: o commit `620c35e0` ainda **não** foi enviado.
- `docs/PR0-SMOOTHING-SCAFFOLDING.md` segue não rastreado, de propósito.
- PR1 validado em jogo pelo usuário (RDR2 / DX12 / RTX 5050); PR2 ainda **not game-run**.
