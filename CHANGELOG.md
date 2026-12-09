# Changelog

## v26.12.09

### Estabilidade & Servidor (`server/src/`)
- **Blobs resilientes (`blobs.ts`):** tratamento de erro no `ReadStream` de `GET /blob/:hex` (evitando crash do servidor), limpeza automática de `.tmp` órfãos em uploads abortados e contabilidade/eviction assíncronos sem travar o Event Loop.
- **Autenticação e convites (`server.ts`, `session.ts`):** validação de senha com `crypto.scrypt` assíncrono, convites one-time consumidos apenas após admissão confirmada, recusa explícita (`bad_resume`) se o host tentar voltar na janela de graça sem `resumeToken` válido e emissão de token `resume` também para membros (reconexão sem reusar convite consumido).
- **Catch-Up, claims e broadcast (`session.ts`):** contadores monotônicos `chatSeq`/`historySeq` mantendo o Catch-Up preciso após o cap de 100/80 itens, teto de 64 claims ativos e dirty-flag em `broadcastCoopState()` evitando broadcasts periódicos vazios.
- **Novos testes de regressão (`blobs_test.js`, `reconnect_test.js`):** cobertura automatizada para blobs concorrentes/abortados, convites, reconexão, Catch-Up e limites de claims.

### Cliente Nativo & Engine (`client/`)
- **Segurança de memória e WebSocket (`flim_engine.c`, `flim_config.h`):** teto de `64 MB` no buffer WebSocket com encolhimento automático após frames grandes e checagem de `NULL` nas alocações críticas.
- **Sincronização e corrida (`flim_engine.c`):** serialização de `handle_msg()` via `g_handleMsgLock` com replay FIFO dos ops retidos na `inThread`, recuperação segura de `do_projload()` em falha, eliminação do TOCTOU em `add_slot()`, proteção de `g_peersJson` com `g_netTextLock` e envio síncrono de `bye` ao desconectar.
- **Launcher & Local Host (`flim.c`, `flim_local_host.h`):** validação completa da injeção da DLL (`WAIT_OBJECT_0` + `GetExitCodeThread`), reutilização correta do `cloudflared.exe` em `%APPDATA%\flcoop\` e ambiente isolado (`CREATE_UNICODE_ENVIRONMENT`) para o servidor filho sem alterar o processo do `FL64.exe`.
- **Otimizações e higiene (`flim_engine.c`):** cálculo de glow em `notes_merge_remote()` reduzido para `O(na + nb)`, fechamento de handles de threads e `DLL_PROCESS_DETACH` seguro contra deadlock; caminhos residuais atualizados para `flcoop`.

### HUD DX11 / Dear ImGui (`flim_imgui.cpp`)
- **Performance e robustez:** cache por geração para `OvState` e `peersJson`, recuperação automática de `DXGI_ERROR_DEVICE_REMOVED`/`RESET`, suporte completo a emojis UTF-16 (surrogate pairs) e exportação para `%APPDATA%\flcoop\exports\`.
- **Melhorias nas 5 abas:** confirmação inline em 2 passos para passar host/remover (`STATUS`), bloqueio de envio offline com feedback claro (`CHAT`), enquetes dinâmicas de 2 a 4 opções com encerramento restrito a host/criador (`VOTACAO`), toast de exportação (`HISTORICO`) e validação de nome/atalhos duplicados + restaurar padrões (`CONFIG`).

### Distribuição & Auto-Updater (`flim_updater.h`, `.github/workflows/release.yml`)
- **Release única em `.zip`:** workflow publica apenas `flcoop-windows-x64.zip` (com `SHA256SUMS.txt` embutido) e aceita tags de 3 ou 4 partes.
- **Auto-updater atualizado:** baixa e extrai `flcoop-windows-x64.zip`, valida SHA-256 e cabeçalho PE de todos os binários e aplica swap atômico com rollback em falha.

## v26.12.08.4

### Distribuição
- **Pacote único `.zip` (`.github/workflows/release.yml`, `README.md`):** adicionado `flcoop-windows-x64.zip` contendo `flcoop.exe`, `flcoop_engine.dll` e `flcoop-server.exe` juntos na release (mantendo os arquivos soltos + `SHA256SUMS.txt` para o auto-updater).

## v26.12.08.3

### Identidade Visual (`flcoop`)
- **Splash de abertura (`client/engine/splash.png`):** substituído o feijão original pela logo transparente da pitaya `flcoop` (`402×277`) exibida ao iniciar o FL Studio.
- **Ícone do executável (`client/launcher/flim.ico`):** novo `.ico` multi-resolução (`16–256 px`) com a pitaya para `flcoop.exe` e `flcoop_engine.dll`.
- **Logo no GitHub (`assets/flcoop-logo.png`, `README.md`):** adicionada a versão com fundo escuro no topo do repositório.

## v26.12.08.2

### Renomeação do projeto para `flcoop`
- **Binários e build (`client/build.bat`, `.github/workflows/release.yml`):** executáveis renomeados para `flcoop.exe`, `flcoop_engine.dll` e `flcoop-server.exe` (evitando colisão com o `flim` original).
- **Auto-updater (`flim_updater.h`):** apontado para `Offrain-code/flcoop`, verificando SHA-256 dos novos binários (`flcoop.exe` e `flcoop_engine.dll`).
- **Configuração, logs e host local (`flim_config.h`, `flim_local_host.h`, `flim_engine.c`, `server.ts`):** config movida para `%APPDATA%\flcoop\flcoop.ini`, log em `%TEMP%\flcoop_engine.log`, `cloudflared.exe` em `%APPDATA%\flcoop\` e servidor identificado como `flcoop-server`.
- **Documentação (`README.md`):** atualizado para `flcoop`, mantendo crédito claro ao projeto original (`fckwader/flim`).

## v26.12.08.1

### Redesign da HUD (ImKit 4.2.0 Monocromático) & 5 Abas
- **Visual monocromático moderno (`flim_imgui.cpp`):** fonte Segoe UI (regular, bold e títulos), paleta grafite escura (`#161618` / `#202024`, zero violeta), cards arredondados e barra de **5 abas em pílula**: `STATUS`, `CHAT`, `VOTACAO`, `HISTORICO` e `CONFIG` (unificando `PERSONALIZAR` e `ATALHOS`).
- **2 estados claros na HUD (`flim_engine.c`, `flim_imgui.cpp`):** removido o 3º estado intermediário confuso; agora a HUD alterna entre **Recolhida** (`420 × 38 px`) e **Expandida** (`600 × 520 px`) com botão explícito `Expandir` / `Recolher` ou `Ctrl+Alt+O`.
- **Arraste pela barra inteira (`flim_engine.c`, `flim_imgui.cpp`):** toda a faixa livre do cabeçalho agora arrasta a HUD nativamente via `HTCAPTION`, preservando cliques nos botões.
- **Seletor de cor grande (`CONFIG`):** anel HSV grande com triângulo interno (`ImGuiColorEditFlags_PickerHueWheel`), preview em tempo real, código hex e botão único **`Aplicar`** (sem "Aplicar para todos").

### Melhorias & Correções
- **Timer da votação em tempo real (`flim_imgui.cpp`):** contagem regressiva (`Encerrando em Xs`) agora atualiza automaticamente a cada segundo sem precisar clicar, com barras de progresso horizontais clicáveis para votar.
- **Botão `×` direto na Sticky Note da grade (`flim_engine.c`, `flim_imgui.h`):** ao passar o mouse no pin, o balão permanece aberto ao mover o cursor até o botão `×` clicável (`FlimNoteDel`), permitindo apagar direto na grade sem ir na aba `STATUS` e sem vazar clique para o FL Studio.
- **Refoco automático no Chat (`flim_imgui.cpp`):** corrigido o foco após enviar mensagem com `Enter` — o cursor volta automaticamente para o campo de texto.
- **Remoção do `Trazer todos para mim` (`U6`):** removido o botão do `STATUS`, o atalho `Ctrl+Alt+F` e o evento `fx.follow` no client, servidor e testes (`protocol.ts`, `session.ts`, `coop_test.js`).

## v26.12.08

### HUD & UI (C++ + Dear ImGui DX11)
- **HUD flutuante em Dear ImGui DX11 (`flim_imgui.cpp`, `flim_imgui.h`, `flim_overlay.h`):** substitui a toolbar antiga por uma barra flutuante monocromática arrastável (drag nativo Win32 via `HTCAPTION`), recolhível (`104 × 28 px`) e expansível (`560 × 400 px`, `Ctrl+Alt+O` ou `[=]`), rodando em swapchain DX11 próprio sem hook no renderer do FL Studio.
- **Diálogos escuros Win32 (`flim_dark.h`, `flim_engine.rc`, `flim.rc`):** tema escuro unificado para Host, Conectar e Launcher, com ações modais adiadas fora do frame ImGui (`PostMessageW`) para evitar crashes de re-entrância.
- **6 abas colaborativas:**
  - **`STATUS`:** participantes online na cor escolhida por cada um, ping em tempo real, aviso de lag `U9` (>150 ms), catch-up de reconexão (`S9`), VSTs ausentes (`E6`), Claims ativos (`U7`), Sticky Notes da sala (com toggle `Mostrar pins`), convites curtos (`S11`) e ações de host (`Passar host` / `Remover`, `S10`).
  - **`CHAT`:** chat global estilo WhatsApp com mensagens coloridas por autor, horário e envio com `Enter`.
  - **`VOTACAO`:** enquetes rápidas (`30/45/60s` ou manual) com opção de voto cego (`S2`) e registro automático do vencedor no `HISTORICO`.
  - **`HISTORICO`:** registrador automático somente leitura (entradas/saídas, edições agrupadas por autor, troca de `.flp`, resultados de votação) + exportação em Markdown (`S8`).
  - **`PERSONALIZAR`:** nome e seletor de cor livre HSV/RGB estilo FL Studio (`U13`) sincronizados via servidor para cursor, tag, status e chat (salvos em `flim.ini`).
  - **`ATALHOS`:** visualização, acionamento e remapeamento (`A–Z`) dos 5 atalhos `Ctrl+Alt+<tecla>` (`O, T, K, N, F`) salvos em `flim.ini`.

### Recursos Colaborativos na Grade & Governança
- **Ping visual (`Ctrl+Alt+Clique`):** pulso animado ancorado na coordenada musical da Playlist ou Piano Roll.
- **Cursor Chat efêmero (`Ctrl+Alt+T`):** bolha rápida de ~5,5 s ao lado do cursor.
- **Sticky Notes na grade (`Ctrl+Alt+N`):** pins discretos e semi-transparentes (~70% opacidade) na Playlist/Piano Roll que expandem em tooltip suave ao passar o mouse e acompanham zoom/scroll.
- **Claim + fila de contenção (`Ctrl+Alt+K`, `U7`):** marca o Pattern atual ou bloco de 4 compassos na Playlist, com fila automática e promoção ao liberar/sair.
- **Follow / Trazer todos para mim (`Ctrl+Alt+F`, `U6`):** beacon `[SIGA]` de 5 s na coordenada musical, banner na HUD e seta direcional na borda se fora do scroll.
- **Aviso de VSTs ausentes (`E6`):** compara plugins do `.flp` recebido com a base local do FL/VST3/CLAP/VST2 e reporta para a sala.
- **Handover de host + remoção (`S10`):** transferência de liderança sem derrubar a sessão (com rotação do `resume` token) e remoção de participantes.
- **Convite curto de uso único (`S11`):** códigos de 6 caracteres (validade padrão de 5 min) aceitos no diálogo `Conectar` sem senha da sala.

### Host Automático, Rede, Performance & Segurança
- **Host local + túnel Cloudflare embutidos (`flim_local_host.h`):** sobe o servidor local automaticamente em porta efêmera livre (loopback + chave dedicada) e baixa/inicia o `cloudflared` sob demanda.
- **Estabilidade de sessão (`server/`, `flim_engine.c`):** grace period de 20 s para o líder com `resume` token, reconexão automática, modo `Merge` padrão, ping ao vivo na HUD e version gate (`S12`).
- **Cursores mais fluidos (`flim_engine.c`):** taxa de envio a 40 Hz, interpolação a 60 FPS e corte de `SetWindowPos` ocioso.
- **Segurança & CI (`flim_updater.h`, `server.ts`, `session.ts`, `flim_engine.c`, `flim_local_host.h`, `release.yml`, `build.bat`):**
  - Verificação SHA-256 no auto-updater, empacotamento SEA do servidor, build C++/DX11 no workflow de release e suíte de testes de integração (`server/test/coop_test.js`).
  - Suporte nativo a TLS (`FLIM_TLS_CERT` + `FLIM_TLS_KEY`) com aviso no boot caso rode fora de loopback sem TLS/proxy confiável.
  - Confiança em `fly-client-ip` / `cf-connecting-ip` desabilitada por padrão (opt-in explícito via `FLIM_TRUST_PROXY=fly|cloudflare`, passado pelo host local apenas quando sobe `cloudflared`).
  - Hash de senha da sala com `scrypt` + salt aleatório de 16 bytes por sessão (e HMAC-SHA256 com chave aleatória de processo para `OWNER_KEY`).
  - ID de cliente gerado com 128 bits criptográficos via `BCryptGenRandom` (`fl-<32hex>`) em vez de `rand()`.

## v26.12.07

### Performance & Sync
- **Server (`server/`):** enabled `TCP_NODELAY` (`req.socket.setNoDelay(true)`) and disabled `perMessageDeflate` on WebSocket connections.
- **Server (`server/`):** single-pass JSON serialization in `Session.broadcast()` (avoids re-serializing per peer) and removed synchronous `JSON.stringify` logging from the op hot path (use `FLIM_DEBUG=1` for verbose op logs).
- **Server (`server/`):** added local relay latency benchmark (`server/test/latency_bench.js`, p50 `0.279ms` / p99 `0.847ms` across 3 peers).
- **Client (`client/engine/flim_engine.c`):** tightened polling, settle, and lock-release timers for lower perceived sync latency:
  - `POLL_MS`: `30ms` -> `16ms` (~60 Hz)
  - `PARAM_SEND_MS`: `60ms` -> `25ms`
  - `NOTES_SCAN_MS` / `NOTES_SETTLE_MS`: `100ms / 250ms` -> `32ms / 100ms`
  - `CLIPS_SETTLE_MS`: `700ms` -> `550ms`
  - `META_SCAN_MS` / `META_SETTLE_MS`: `150ms / 300ms` -> `60ms / 140ms`
  - `LOCK_IDLE_MS` / `ULOCK_IDLE_MS`: `600ms / 1000ms` -> `350ms / 500ms`

### Auto-Updater & Releases
- **Launcher (`client/launcher/flim.exe`):** added built-in GitHub Releases auto-updater (`flim_updater.h`) using WinHTTP. Checks `Offrain-code/flim` before launching FL Studio, validates PE binaries, performs atomic swap with rollback, and relaunches automatically.
- **CI (`.github/workflows/release.yml`):** automated Windows build (`flim.exe` + `flim_engine.dll`) and GitHub Release publishing on `v*` tags.
