# Save My Saves (PS5)

[English](README.md) | **Português (Brasil)**

Aplicativo nativo para **PS5 desbloqueado** que substitui o *Cloud Saves* da PS Plus, oferecendo **sincronização bidirecional (ida e volta)** de saves de jogos de **PS5 (`PPSA#####`)** e **PS4 (`CUSA#####`)** diretamente com o **Google Drive** — sem depender de PC nem da PSN.

---

## Capturas de Tela

![Tela Principal de Saves](assets/screenshots/main-ui.png)

| Ações por Jogo (Enviar / Restaurar) | Menu da Conta Google Drive |
| :---: | :---: |
| ![Detalhes do Jogo](assets/screenshots/game-detail.png) | ![Menu Google Drive](assets/screenshots/drive-menu.png) |

---

## Recursos

- **100% autônomo no PS5:** empacotamento ZIP, verificação de integridade `SHA-256`, Google OAuth Device Flow e transferências HTTPS (TLS 1.2/1.3 via `mbedTLS` com bundle CA embutido) rodam nativamente no console.
- **Compatível com DNS de bloqueio da Sony:** comunica-se apenas com `oauth2.googleapis.com`, `www.googleapis.com`, `prosperopatches.com` / `orbispatches.com` (para nomes e capas dos jogos) e `raw.githubusercontent.com` / `api.github.com` / `github.com` / `objects.githubusercontent.com` (para atualizações opcionais).
- **Interface nativa na TV (10-foot):** atalho instalado na aba **Mídia** (`SMSV00001`), controlado 100% pelo **DualSense** (`D-Pad` / `Analógico`, `✕`, `○`, `L1`/`R1`), e opcionalmente acessível de qualquer navegador mobile/desktop na rede local (`http://<IP_DO_PS5>:8089/` definindo `bind_loopback_only` como `false`).
- **Interface bilíngue (`pt-BR` e `en-US`):** alterne o idioma diretamente pelo botão de bandeira na barra superior sem reiniciar o daemon.
- **Self-Updater integrado e Auto-Update opcional:** verifique novas versões direto pelo rodapé, valide obrigatoriamente o `SHA-256` no binário de staging antes da substituição atômica e recarregue ao vivo via ELF Loader local (`127.0.0.1:9021`).
- **Auto-Sync seguro com detecção de uso (Local → Nuvem):**
  - **Proteção unidirecional:** o Auto-Sync **nunca** sobrescreve saves locais automaticamente. Restaurações da nuvem (`Somente Nuvem`, `Nuvem mais nova`, `Conflito`) sempre exigem ação explícita do usuário.
  - **Catch-Up no Boot (Payload Manager):** ao iniciar o daemon, verifica todos os perfis contra o Google Drive e envia pendências (resolve desligamento direto, queda de energia e *kernel panic*).
  - **Catch-Up ao abrir o app:** abrir o app dispara automaticamente a verificação de pendências locais.
  - **Pós-fechamento do jogo:** aguarda o jogo encerrar e estabilizar (`auto_sync_delay_sec`, padrão `20s`) antes de enviar.
  - **Sync periódico em sessões longas:** a cada `15 minutos` (`auto_sync_interval_sec`, padrão `900s`), se o save mudou, **não estiver montado** (`getfsstat()`), tiver `mtime` estável e estiver dentro de `auto_sync_ingame_max_mb` (padrão `512 MB`), sobe em segundo plano com segurança.
  - **Empacotamento seguro em passada única:** calcula o `SHA-256` enquanto cria o ZIP, verifica mounts ativos antes/durante/depois e revalida `size`, `mtime`, `inode` e quantidade de arquivos — abortando se algo mudar no meio da leitura.
- **Upload Resumível e Transferências Otimizadas:** saves acima de `4 MB` usam **`uploadType=resumable`** da API do Google Drive em fatias de `32 MB` (`Content-Range`) com retomada automática em quedas de rede, buffers TCP ajustados (`SO_SNDBUF`/`SO_RCVBUF` até `2 MB`, `TCP_NODELAY`, timeout de envio de `30s`), buffer de I/O de `128 KB` e progresso ao vivo (`%`, MB e `MB/s`) na barra de status — mantendo **1 único `.zip` atômico e íntegro** por jogo no Drive.
- **Empacotamento ZIP Rápido (modo Store):** saves criptografados de PS5/PS4 são empacotados com `MZ_NO_COMPRESSION` usando leitura/escrita sequencial bufferizada (`256 KB` / `512 KB`), mantendo a validação completa de integridade por SHA-256.
- **Restauração atômica e backup local obrigatório:** toda restauração valida `Content-Length`, cria backup local automático (mantendo os 3 mais recentes por jogo), extrai em diretório de *staging* no mesmo filesystem, valida o `SHA-256` integral contra o `manifest.json`, preserva o `mtime` original e faz `rename()` atômico com rollback em caso de erro.

---

## Instalação Rápida (Usuários)

O `Save-My-Saves.elf` é **auto-instalável** — na primeira execução, ele cria automaticamente o atalho **Save My Saves** na aba **Mídia** do PS5 (`SMSV00001`).

### Opção 1: Payload Manager (Recomendado)
1. No **Payload Manager**, adicione esta URL de repositório:
   ```text
   https://raw.githubusercontent.com/clarexfather/savemysaves-ps5/main/pldmgr/payloads_v2.json
   ```
2. Instale o **Save My Saves**, ative o **Autoload** (para o Auto-Sync rodar em todo boot) e execute-o.
3. Abra o **Save My Saves** na aba **Mídia** do PS5 e escaneie o QR Code para conectar seu Google Drive.

### Opção 2: Envio direto via ELF Loader
1. Baixe o `Save-My-Saves.elf` na página de [Releases](https://github.com/clarexfather/savemysaves-ps5/releases/latest).
2. Envie o `Save-My-Saves.elf` para o ELF Loader do PS5 (porta `9021`).
3. Abra o **Save My Saves** na aba **Mídia** do PS5 e conecte seu Google Drive.

---

## Arquitetura

- **Daemon nativo (`Save-My-Saves.elf`):** compilado com `ps5-payload-sdk` (`-march=znver2`) + `mbedTLS` estático (`-O3 -march=znver2`, `AES-NI`); hospeda a WebUI na porta `8089`, instala automaticamente o atalho na aba Mídia (`SMSV00001`) e executa a thread de Auto-Sync.
- **Atalho na aba Mídia (`SMSV00001`):** registrado automaticamente na primeira execução via `sceAppInstUtilAppInstallAll`, abrindo `http://127.0.0.1:8089/` no `SceNKWebProcess`.

### Estrutura no Google Drive
```text
Meu Drive/
  savemysaves-ps5/
    <nome_do_perfil>/
      manifest.json
      <TITLE_ID>_PS5.zip
      <TITLE_ID>_PS4.zip
```

### Caminhos Locais no PS5
- `/data/pldmgr/payloads/local/save-my-saves/Save-My-Saves.elf` — binário do daemon (autoload do Payload Manager)
- `/user/app/SMSV00001/sce_sys/{param.json, icon0.png}` — tile na aba Mídia
- `/data/savemysave/config.json` — tokens OAuth e configurações
- `/data/savemysave/backups/` — backups `.zip` automáticos pré-restauração
- `/data/savemysave/cache/` — cache de nomes e capas de jogos

---

## Como Compilar

### 1. Credenciais Google OAuth
1. Crie um Client ID OAuth 2.0 do tipo **TVs and Limited Input devices** no Google Cloud Console (com a **Google Drive API** ativada).
2. Copie `oauth.env.example` para `oauth.env` e preencha `SAVEMYSAVE_CLIENT_ID` e `SAVEMYSAVE_CLIENT_SECRET`.

### 2. Compilar via Docker
Construa a imagem reproduzível uma única vez (`ubuntu:24.04` + `ps5-payload-sdk v0.50` + `mbedTLS v3.6.2`):
```bash
docker build -t savemysave-dev:latest .
```

Compile `Save-My-Saves.elf` (bash / PowerShell; no `cmd.exe` do Windows, substitua `${PWD}` por `%cd%`):
```bash
docker run --rm -v "${PWD}:/work" savemysave-dev:latest make clean all
```

### 3. Enviar para o PS5
Com FTP (`:2121`) e ELF Loader (`:9021`) ativos no PS5:
```bash
python deploy.py <IP_DO_PS5>
```

---

## Configurações (`/data/savemysave/config.json`)

| Chave | Padrão | Descrição |
| :--- | :---: | :--- |
| `language` | `"pt-BR"` | Idioma da interface (`"pt-BR"` ou `"en-US"`). Alterável pela TV. |
| `auto_sync_enabled` | `true` | Ativa o Auto-Sync em segundo plano (boot, abertura, fechamento e periódico). |
| `auto_sync_delay_sec` | `20` | Tempo de estabilização (segundos) antes de enviar após parar de alterar. |
| `auto_sync_interval_sec` | `900` | Intervalo do sync periódico durante o jogo em segundos (padrão: 15 min). |
| `auto_sync_ingame_max_mb` | `512` | Tamanho máximo (MB) para sync periódico em jogo (`0` = ilimitado). |
| `auto_backup_before_restore` | `true` | Cria backup local `.zip` antes de sobrescrever o save ao restaurar. |
| `auto_update_enabled` | `false` | Ativa atualizações automáticas em segundo plano quando houver nova release verificada. |
| `bind_loopback_only` | `true` | Restringe a WebUI apenas a `127.0.0.1` por padrão para segurança. Defina `false` para liberar acesso pela LAN (`http://<IP_DO_PS5>:8089/`). |
| `console_name` | *(auto)* | Identificador gravado no `manifest.json` para detecção de conflitos entre múltiplos PS5s (detectado automaticamente pelo modelo + final do serial). |

---

## Créditos

O Save My Saves não seria possível sem a comunidade de homebrew do PS5 e os projetos open-source nos quais ele se apoia:

- **[PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk)** (por John Törnblom e contribuidores) — toolchain e bibliotecas nativas para payloads de PS5.
- **[PS5 Payload Manager (`pldmgr`)](https://github.com/itsPLK/ps5-payload-manager)** (por `itsPLK`) — formato de catálogo (`payloads_v2.json`), autoload e integração de atualizações.
- **[PROSPEROPatches](https://prosperopatches.com/)** & **[ORBISPatches](https://orbispatches.com/)** — consulta de títulos e capas dos jogos.
- **Bibliotecas de Terceiros:** [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [cJSON](https://github.com/DaveGamble/cJSON), [miniz](https://github.com/richgel999/miniz), [qrcode-generator](https://github.com/kazuhikoarase/qrcode-generator) e [Certificados Raiz da Mozilla](https://wiki.mozilla.org/CA/Included_Certificates).

Veja [THIRD_PARTY.md](THIRD_PARTY.md) para a lista completa de atribuições e licenças.

---

## Licença

Este projeto é licenciado sob a **GNU General Public License v3.0 (GPL-3.0)** — veja o arquivo [LICENSE](LICENSE) para mais detalhes.

---

## Apoie o Projeto

O Save My Saves é gratuito e open-source. Se ele ajudou a proteger seus saves e você quiser apoiar o desenvolvimento contínuo:

- **Ko-fi (Cartão / PayPal):**

  [![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/clarexfather)

  <img src="assets/kofi-qr.png" alt="QR Code Ko-fi" width="180" />

- **Pix (Brasil):** chave e-mail `clarexfather@gmail.com`
