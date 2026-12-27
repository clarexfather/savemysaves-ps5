# Save My Saves — Software Design Document (SDD)

## 1. Visão Geral

O **SaveMySave** é um aplicativo nativo para **PS5 desbloqueado** que substitui o *Cloud Saves* da PS Plus, oferecendo **sincronização bidirecional (ida e volta)** de saves de jogos de PS5 (`PPSA#####`) e PS4 (`CUSA#####`) diretamente com o **Google Drive**, sem depender de PC ou navegador externo.

### Objetivos Principais
- **100% autônomo no console:** todo o empacotamento, cálculo de integridade (SHA-256), autenticação OAuth e transferência HTTPS acontecem nativamente no PS5 via `mbedTLS`.
- **Compatível com DNS de bloqueio da Sony:** comunica-se apenas com `oauth2.googleapis.com`, `www.googleapis.com` e `prosperopatches.com` / `orbispatches.com` (nenhum domínio da Sony é acessado).
- **Experiência nativa na TV:** atalho instalado na aba **Mídia** (`SMSV00001`), interface 10-foot controlada 100% por **D-Pad + `✕` / `○`** no DualSense.
- **Segurança contra corrupção:** nunca lê nem sobrescreve saves de jogos abertos; cria backup local automático antes de qualquer restauração.

---

## 2. Arquitetura Atual (v1.0)

```
+-------------------------------------------------------------------+
| PS5 Home Screen (Aba Mídia)                                       |
|   Tile SMSV00001 (/user/app/SMSV00001/sce_sys/param.json)         |
|   deeplinkUri -> http://127.0.0.1:8089/ (SceNKWebProcess)         |
+-------------------------------+-----------------------------------+
                                | HTTP / JSON (localhost:8089)
                                v
+-------------------------------------------------------------------+
| Daemon Nativo: savemysave-ps5.elf (ps5-payload-sdk + mbedTLS)     |
|                                                                   |
|  - HTTP Server + WebUI embutida (src/main.c, src/webui.h)         |
|  - Save Scanner + ZIP Streaming (src/saves.c, miniz)              |
|  - Google OAuth Device Flow + Drive API v3 (src/https.c, gdrive.c)|
|  - Sync Engine Bidirecional (src/sync.c)                          |
|  - Metadata Cache (src/meta_cache.c -> /data/savemysave/cache/)   |
|  - Auto-Sync Watcher Thread (pós-fechamento do jogo)              |
+-------------------------------+-----------------------------------+
                                | TLS 1.2/1.3 (mbedTLS estático)
                                v
+-------------------------------------------------------------------+
| Google Drive: Meu Drive / savemysaves-ps5 / <username> /          |
|   - manifest.json (version, uid, console, updated_at, saves[])    |
|   - <TITLE_ID>_PS5.zip / <TITLE_ID>_PS4.zip                       |
+-------------------------------------------------------------------+
```

### Estrutura Local no PS5
- `/data/pldmgr/payloads/local/savemysave/savemysave-ps5.elf` — binário do daemon (compatível com autoload do Payload Manager).
- `/user/app/SMSV00001/sce_sys/{param.json, icon0.png}` — tile da tela inicial registrado via `sceAppInstUtilAppInstallAll`.
- `/data/savemysave/config.json` — tokens OAuth, `last_sync_at`, `console_name`, `auto_sync_enabled`, `auto_sync_delay_sec`.
- `/data/savemysave/backups/` — backups `.zip` automáticos criados antes de restaurar saves da nuvem.
- `/data/savemysave/cache/` — cache permanente de nomes (`<TID>.txt`) e capas HD (`<TID>.img`).

### Rotina de Auto-Sync Seguro (v1.2 — Boot, Abertura, Fechamento e Sessões Longas)
- **Direção 100% unidirecional (local → nuvem):** o Auto-Sync **nunca** sobrescreve saves locais automaticamente; restaurações da nuvem (`CLOUD_ONLY`, `CLOUD_NEWER`, `CONFLICT`) ocorrem apenas por ação explícita do usuário na UI.
- **Catch-Up no Boot (Payload Manager):** ao iniciar o daemon, consulta o `manifest.json`, faz *full scan* de todos os perfis e envia pendências (`LOCAL_ONLY` / `LOCAL_NEWER`) com retentativas curtas enquanto o Wi-Fi do PS5 conecta. Resolve desligamento direto, queda de energia e *kernel panic*.
- **Catch-Up ao abrir o app (`POST /api/app_open`):** ao abrir o tile `SMSV00001`, dispara a mesma verificação de pendências (com *cooldown* de 60s).
- **Fechamento do jogo (`auto_sync_delay_sec`, padrão `20s`):** após o jogo fechar e o container `sdimg_` desmontar, aguarda `20s` e envia silenciosamente.
- **Durante sessões longas (`auto_sync_interval_sec`, padrão `900s` = 15 min):** se o save mudou, o `sdimg_` não está montado (`getfsstat()`) e o `mtime` está estável há >= `20s` (e dentro de `auto_sync_ingame_max_mb`, padrão `512 MB`), envia em background.
- **Leitura segura em passada única:** `saves_pack_zip_with_hash()` calcula o `SHA-256` enquanto empacota o ZIP, checa `getfsstat()` antes/durante/depois e valida `stat()` (`size`, `mtime`, `inode` e contagem de arquivos) ao final — descartando o ZIP se qualquer arquivo mudou ou remontou durante a leitura. Se o `SHA-256` for igual ao da nuvem, pula o reenvio e atualiza apenas o `mtime` no manifesto.
- **Upload Resumível (`uploadType=resumable`):** saves `> 4 MB` são enviados em fatias de `8 MB` com `Content-Range` e retomada automática em caso de queda de rede, mantendo **1 único `.zip` íntegro e atômico** no Google Drive.

---

## 3. Auditoria de Qualidade, Segurança e UX (v1.1 Hardening Tracker)

Itens levantados na auditoria paralela (Bugs, Segurança/Riscos e UX/Mensagens), ordenados do mais crítico para o menos crítico.

### Fase 1 — Críticos (Segurança, Integridade e Estabilidade)
- [x] **C1 — Restauração Atômica, Verificação de Integridade e Backup Obrigatório** (`src/https.c`, `src/saves.c`, `src/sync.c`): validar `Content-Length` no download (rejeitar truncamento), abortar restauração se o backup de segurança falhar, extrair em diretório de *staging* no mesmo filesystem, verificar `SHA-256` contra o `manifest.json` e efetuar troca atômica (com rollback em caso de erro e limpeza de arquivos órfãos).
- [x] **C2 — Verificação de Certificado TLS (`MBEDTLS_SSL_VERIFY_REQUIRED`)** (`src/ca_bundle.h`, `src/https.c`): embutir bundle enxuto de raízes CA confiáveis (Google Trust Services, GlobalSign, DigiCert, ISRG/Let's Encrypt) e exigir validação X.509 com SNI em todas as conexões HTTPS; evitar `mbedtls_ssl_close_notify` se o handshake falhar.
- [x] **C3 — Proteção Anti-CSRF e Correção de DOM XSS** (`src/main.c`, `src/webui.h`, `src/config.h`): exigir cabeçalho `X-SMS-Req: 1` em todos os `POST /api/*`; adicionar opção configurável `bind_loopback_only` no `config.json` (padrão `false` para permitir acesso via PC na LAN); escapar todas as strings dinâmicas (`title_name`, `title_id`, `username`) no frontend antes de renderizar no DOM.
- [x] **C4 — Prevenção de Buffer Overflow em `snprintf` e Integer Overflow em `decode_chunked`** (`src/https.c`, `src/gdrive.c`): usar append seguro com verificação de truncamento na montagem de cabeçalhos HTTP e corpos OAuth; corrigir checagem de limites em `decode_chunked()` (`chunk_sz > raw_len - pos`) e limitar alocação máxima de `read_full_http_response()` (4 MB).
- [x] **C5 — Eliminação de Data Races e Corrupção do `config.json`** (`src/config.c`, `src/main.c`, `src/gdrive.c`): serializar `config_save()` com mutex próprio, arquivo temporário seguro e permissões restritas (`0700` dir / `0600` arquivo); usar snapshots de `AppConfig` e `CloudManifest` fora de `app->mu` durante I/O de rede; proteger todas as leituras de `cfg`/`modal` e checar `busy` nos endpoints mutáveis.
- [x] **C6 — Preservação de `mtime` na Restauração** (`src/saves.c`, `src/sync.c`, `src/main.c`): restaurar o `mtime` original dos arquivos extraídos via `utimes()` (evitando falso `LOCAL_NEWER` e loop de re-upload no Auto-Sync) e sincronizar o estado do watcher após restauração manual.
- [x] **C7 — Restrição Estrita de `is_safe_rel_path()` ao `title_id` Alvo** (`src/saves.c`): validar prefixo exato `savedata_prospero/<tid>/` ou `savedata_prospero_meta/user/<tid>/` (e equivalentes PS4) para impedir sobrescrita entre jogos por ZIP adulterado.

### Fase 2 — Altos (Confiabilidade Operacional)
- [x] **H1 — Bloquear Upload e Restauração com Jogo Aberto + Checagem TOCTOU** (`src/main.c`): verificar `is_title_running()` antes de todos os uploads/downloads manuais e em lote, e revalidar antes de extrair/após empacotar.
- [x] **H2 — Merge de `manifest.json` Multi-Console Antes do `PATCH`** (`src/sync.c`, `src/gdrive.c`): recarregar o `manifest.json` mais recente do Drive antes de salvar alterações, mesclando apenas o `title_id` atualizado para evitar perda de dados entre múltiplos PS5s.
- [x] **H5 — Checagem de Espaço Livre (`statvfs`), Limpeza de `/tmp` e Rotação de Backups** (`src/saves.c`, `src/config.c`, `src/main.c`): limpar `/data/savemysave/tmp/` no boot, verificar espaço livre (`>= 2.2x` tamanho do save) antes de empacotar/restaurar e manter no máximo os 3 backups locais mais recentes por `(uid, title_id)`.
- [x] **H6 — Timeouts de Socket e Atendimento Concorrente no Servidor HTTP** (`src/main.c`): aplicar `SO_RCVTIMEO`/`SO_SNDTIMEO` (5s) nos sockets aceitos e atender conexões em threads detached curtas para impedir travamento da WebUI.
- [x] **H7 — Eliminar Race de Índice em `/api/sync` e `/api/sync_selected`** (`src/main.c`, `src/webui.h`): identificar saves por `title_id` + `is_ps5` (mantendo compatibilidade com índice) e rejeitar mutações enquanto `busy`.
- [x] **H8 — Backoff Exponencial no `auto_sync_thread`** (`src/main.c`): aplicar backoff (30s → 2m → 10m → 30m) em falhas consecutivas por jogo e notificar apenas 1 vez por sequência de erro; atualizar `status_bar` durante o auto-sync.

### Fase 3 — UX, Mensagens e Tradução (pt-BR)
- [x] **UX1 — Correção de `statusMsg`, `CONFLICT`, `cloud_loaded` e Erros em Lote** (`src/main.c`, `src/webui.h`): expor `cloud_loaded` em `/api/state`, exibir conflitos no cabeçalho e no resumo de lote, mostrar modal `MESSAGE` quando operações em lote tiverem falhas, corrigir falso sucesso em `JOB_DEVICE_AUTH` se o manifesto falhar e validar `config_has_oauth_client()` em todos os endpoints.
- [x] **UX2 — Barra de Progresso, Estágios Indeterminados e Ações Disponíveis** (`src/webui.h`, `src/saves.c`, `src/sync.c`, `src/https.c`): usar `total = 0` em etapas sem bytes, corrigir `fmtSz(0)`, renomear `"Arquivos processados"` → `"Saves processados"`, remover instruções obsoletas (`[Quadrado]`, `[Triangulo]`, `OPTIONS`), ocultar/desabilitar botões indisponíveis em `ovGame` e avisar sobre restauração `CLOUD_ONLY` em console sem slot inicial no `savedata.db`.
- [x] **UX3 — Polimento de Português, Acentuação, Singular/Plural e Erros Legíveis** (`src/webui.h`, `src/main.c`, `src/gdrive.c`, `src/https.c`, `src/saves.c`, `src/sync.c`): padronizar UTF-8 com acentos/cedilhas, pluralização correta e tradução clara de erros HTTP/TLS/OAuth.

### Fase 4 — Médios e Baixos (Higiene de Código e Resiliência)
- [x] **M1/L1 — `src/meta_cache.c`**: salvar `status_code` antes de `https_response_free()` (para gravar `.miss` em 404); restringir hosts de download de ícones a `prosperopatches.com` / `orbispatches.com` (e `cdn.*`) com limite de 2 MB.
- [x] **M2/L2 — `src/saves.c`**: falhar `saves_compute_hash()` se `fopen()` falhar; corrigir underflow em `zip_read_cb()`; permitir fallback para `meta_cache_read_title()` se `param.json` estiver ausente ou sem `titleName`.
- [x] **M3/L3 — `src/gdrive.c`**: escapar `'` e `\` nas queries do Drive; implementar retry automático em HTTP `401` (renovando token) e backoff em `429`/`5xx`; recriar arquivo em caso de `404` no `PATCH`; ampliar buffer `enc_ref` para 2048 bytes.
- [x] **M4/L4 — `src/https.c`**: alocar `TlsConn` na heap em `https_upload_file` e `https_download_file`; proteger `auth_bearer == NULL`; detectar `Transfer-Encoding` com `chunked` de forma case-insensitive.
- [x] **M5/L5 — `src/main.c`**: alocar `CloudManifest` na heap em `worker_thread` e `auto_sync_thread`; checar retorno de `pthread_create()`; usar `struct kinfo_proc` em `kill_previous_instance()`; remover loop morto em `meta_enrich_thread`.
- [x] **M6/L6 — `src/webui.h` e Limpeza**: adicionar guarda in-flight no `poll()`, fechar modais locais quando o backend abrir `ovProg`/`ovMsg`, dar `blur()` durante `ovProg`, bloquear `L1`/`R1` com modais abertos, iterar todos os slots de `navigator.getGamepads()`, documentar `L1`/`R1` no rodapé; remover arquivos legados não usados (`src/ui.c`, `src/ui.h`, `launcher/`) e atualizar `README.md`.

---

## 4. Backlog & Evoluções Planejadas

### P0 — Sync Incremental por Blocos (*Chunked Delta*) para Saves Grandes (FORA DESTA RELEASE)
**Problema:** jogos como *Gran Turismo 7* geram containers `sdimg_` de ~1 GB. Mesmo subindo apenas ao fechar o jogo, reenviar 1 GB inteiro a cada sessão consome bastante banda de upload e tempo.

**Base Técnica:** os containers `sdimg_` do PS5 usam criptografia por setor (**AES-XTS**), o que significa que setores não modificados entre dois saves permanecem **bit-a-bit idênticos**.

**Design Proposto (Híbrido):**
- **Saves pequenos (`<= 32 MB`):** continuam como `.zip` único (simples e fácil de baixar manualmente no Drive).
- **Saves grandes (`> 32 MB`):**
  1. Dividir cada arquivo grande em blocos fixos de **4 MB** (ex.: 1 GB = ~256 blocos).
  2. Calcular `SHA-256` por bloco e armazenar a lista ordenada de hashes em uma receita `<TITLE_ID>_recipe.json` no Google Drive.
  3. Subir blocos para uma subpasta content-addressed (`chunks/<sha256>.bin`) — em cada novo sync, enviar **apenas os blocos cujo hash ainda não existe no Drive** (redução esperada de **90–99%** de tráfego).
  4. Na restauração, baixar os blocos listados na receita, remontar o arquivo local em `/data/savemysave/tmp/`, validar o `SHA-256` integral do arquivo final e só então substituir o save (após backup local).
  5. Implementar *garbage collection* opcional para remover chunks órfãos que não são mais referenciados por nenhuma receita.

### P1 — Múltiplos Consoles & Histórico de Versões
- **Seletor de console na restauração (opcional):** permitir escolher se o usuário prefere o modo atual compartilhado (`savemysaves-ps5/<usuario>/`) ou isolamento por console (`savemysaves-ps5/<console>/<usuario>/`).
- **Histórico de snapshots:** manter as últimas `N` versões de cada save no Google Drive (ou explorar as revisões nativas da Drive API) com tela de "Restaurar versão anterior".

### P2 — Configurações na Interface da TV
- Tela dedicada de **Configurações** no app permitindo ajustar pelo DualSense:
  - `auto_sync_delay_sec` (10s / 20s / 30s / 60s)
  - `console_name` personalizado (ex.: `PS5-Sala`)
  - `bind_loopback_only` (restringir WebUI apenas a `127.0.0.1` vs permitir acesso via PC na LAN)
  - Lista de exclusão do Auto-Sync por jogo (ex.: pausar auto-sync só para um jogo específico)
  - Limpeza de backups locais antigos em `/data/savemysave/backups/`

### P2.5 — Upload Resumível (`uploadType=resumable`) no Google Drive (IMPLEMENTADO na v1.2)
- Uploads `> 4 MB` usam `uploadType=resumable` em fatias de `8 MB` com retomada automática (`Content-Range: bytes */<total>`) e commit atômico no Google Drive.

### P3 — Suporte a Restauração de `savedata.db` em PS5 Novo
- Investigar registro automático de saves restaurados em `/system_data/savedata/<uid>/db/user/savedata.db` para casos onde o jogo ainda nunca criou um save inicial no console de destino.

### P4 — Outros Provedores de Nuvem / Rede Local
- Abstrair a interface de storage (`gdrive.h` → `storage.h`) para suportar futuramente **WebDAV / Nextcloud / S3 / SMB/NAS local** além do Google Drive.
