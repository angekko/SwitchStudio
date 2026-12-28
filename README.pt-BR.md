<div align="center">

<img src="app/icon.jpg" alt="SwitchStudio Logo" width="128" height="128" style="border-radius: 24px;" />

# SwitchStudio

**Gravador de Gameplay 720p30 / 720p60 Standalone, Estúdio de Microfone USB Broadcast & Live Stream Direto no Nintendo Switch (Atmosphère CFW)**

**Zero PC · Zero Placa de Captura · Zero OBS**

[![Build SwitchStudio](https://github.com/angekko/SwitchStudio/actions/workflows/build.yml/badge.svg)](https://github.com/angekko/SwitchStudio/actions/workflows/build.yml)
![Versão](https://img.shields.io/badge/vers%C3%A3o-v3.4.0%20%2F%20sys--studio%20v1.6.0-00d8ff?style=flat)
![Plataforma](https://img.shields.io/badge/plataforma-Nintendo%20Switch%20(Atmosph%C3%A8re)-e60012?style=flat)
![Licença](https://img.shields.io/badge/licen%C3%A7a-GPL--3.0-green?style=flat)

[🇺🇸 English](README.md) · 🇧🇷 **Português (Brasil)**

</div>

---

## O que é o SwitchStudio?

O **SwitchStudio** transforma o seu Nintendo Switch (com Atmosphère CFW) em um **estúdio completo de gravação e transmissão ao vivo 100% independente**.

Grave horas de gameplay em 720p a 30 ou 60 fps com áudio em duas trilhas direto no microSD, OU faça **live stream direto do Switch pelo Wi-Fi** para **YouTube, Twitch, Kick ou servidor RTMP/RTMPS personalizado** — com a sua voz no headset USB ou somente com o som do jogo, **sem PC, sem placa de captura e sem OBS**.

## Capturas de tela

A aba **Gravar** mostra primeiro o atalho e as opções principais; descendo, ficam som, voz e o resto. Nela você pode testar o microfone, equilibrar o volume da voz e do jogo e escolher quanto o som do jogo diminui quando você fala.

[![Aba Gravar com o atalho L + R + ↑, quadros por segundo, Gravar Tudo e opções do microfone](docs/screenshots/record.jpg)](docs/screenshots/record.jpg)

| Live · YouTube, Twitch, Kick e RTMP personalizado | System · Atalhos e diagnóstico de áudio |
| :---: | :---: |
| [![Aba Live com as plataformas, a chave de transmissão e o botão Preparar live](docs/screenshots/live.jpg)](docs/screenshots/live.jpg) | [![Aba System com atalhos do controle, estado da última sessão e diagnóstico do microfone](docs/screenshots/system.jpg)](docs/screenshots/system.jpg) |

*Gravar e Live: telas da v3.4.0 desenhadas no PC pelo próprio código do aplicativo; no console a letra é um pouco diferente. System: v3.2.0 em um Switch OLED.*

### Principais Recursos

| Recurso | Detalhes |
|---|---|
| **Live Direto Multi-Plataforma (Zero PC)** | Transmissão nativa **RTMP e RTMPS (TLS 1.2)** direto do console para **YouTube**, **Twitch**, **Kick** ou **RTMP/RTMPS Custom** (incluindo OBS/NGINX na rede local). |
| **Live com Voz OU Somente Jogo** | Funciona perfeitamente **sem microfone** (apenas áudio do jogo) ou mixado com headset USB / P2. |
| **Microfone USB 24-bit Universal (`usb:hs` MITM)** | Interceptação cirúrgica libera o microfone de **qualquer headset USB UAC1** (dongles sem fio e headsets com fio) mantendo o som do jogo 100% nativo no fone. |
| **Voz Pro DSP (Qualidade Broadcast)** | Filtro passa-alta **80 Hz** anti-sopro, **Noise Gate** com histerese, **compressor vocal 3.5:1**, **Auto-Ducking** (abaixa o jogo suavemente quando você fala) e limiter. |
| **Gravador MKV 720p Dual-Track Zero-Gap (30 ou 60 fps)** | Buffer assíncrono em RAM (1 MiB, 3,5 MiB a 60 fps) grava `720p H.264 + PCM 48 kHz` sem cortes em `/videos/SwitchStudio/*.mkv` com **Trilha 1 (Jogo+Voz Estéreo)** e **Trilha 2 (Voz Isolada Mono)** + auto-split FAT32 + marcação de Highlights. |
| **App OLED + Player de Vídeo Integrado** | Interface GPU em 60 FPS (`SDL2` + fonte nativa do Switch), osciloscópio/VU ao vivo, teste de voz de 3s com retorno no fone, suporte a toque + controle e **Player MKV 720p integrado (30 e 60 fps)** com troca de trilha (`X`) e pulo entre Highlights (`ZL`/`ZR`). |
| **Idioma Automático (PT-BR / Inglês)** | Detecta automaticamente o idioma do console e permite trocar instantaneamente nas configurações. |
| **Chave de Live 100% na RAM** | Sua chave de transmissão trafega apenas via IPC local (`ss:live`) em memória RAM, **nunca é salva no cartão SD** e é zerada ao apagar ou reiniciar. |

---

## Instalação (30 Segundos)

1. Baixe o arquivo **`SwitchStudio-v3.4.0.zip`** mais recente na aba [Releases](https://github.com/angekko/SwitchStudio/releases).
2. Extraia tudo direto na **raiz do cartão microSD**:
   ```text
   sdmc:/
   ├── atmosphere/exefs_patches/SwitchStudio/
   │   └── (2 × .ips)
   ├── atmosphere/contents/420000000000c000/
   │   ├── exefs.nsp
   │   ├── mitm.lst
   │   ├── toolbox.json
   │   └── flags/boot2.flag
   └── switch/SwitchStudio/
       └── SwitchStudio.nro
   ```
3. **Reinicie o Switch** no Atmosphère CFW.
4. Abra o **SwitchStudio** pelo Homebrew Menu!

> **Validado em hardware real:** Nintendo Switch OLED — Horizon OS 23.5.0 + Atmosphère CFW.  
> **Nota:** o SwitchStudio usa o gravador do próprio console (`grc:d`). No sistema 23.5.0 ele grava tudo o que aparece na TV: jogos, menu HOME, homebrew e configurações. Em outras versões do sistema, grava só os jogos (veja [Gravar Tudo](#4-gravar-tudo-ligado-de-fábrica)).

---

## Guia Rápido de Uso

### 1. Como Fazer Live (YouTube, Twitch, Kick e Custom RTMP/RTMPS)
1. Abra o **SwitchStudio** e aperte **`R`** para ir até a aba **Live**.
2. Use **`Esq` / `Dir`** (ou toque) para escolher a plataforma:
   * **YouTube:** servidor `rtmps://a.rtmps.youtube.com:443/live2` já pronto *(dica: deixe Início e Encerramento Automáticos ativados no YouTube Studio para controlar tudo só pelo Switch).*
   * **Twitch:** servidor Global RTMPS (`rtmps://ingest.global-contribute.live-video.net:443/app`) já pronto.
   * **Kick:** aperte **`ZL`** (ou toque na caixa de servidor) para informar a URL RTMPS do painel do Kick.
   * **Custom RTMP:** aperte **`ZL`** para informar qualquer `rtmps://host:porta/app` ou `rtmp://ip:1935/live` (ex.: OBS/NGINX local).
3. Aperte **`A`** e digite sua **Chave de Transmissão** (fica só na RAM, nunca vai pro SD).
4. Aperte **`X`** para **Preparar Live** (ou **`Y`** para um **Ensaio de 15 s** que valida conexão, vídeo e AAC sem publicar nada!).
5. Saia com **`+`**, abra o jogo e **segure `L + R + ↓` por 1,5 segundo** para entrar ao vivo!
   * **LED azul do botão HOME piscando rápido:** Conectando / aguardando quadro-chave
   * **LED azul respirando lentamente:** **AO VIVO NO AR!**
   * Repita **`L + R + ↓` (1,5s)** para encerrar a live.

### 2. Gravação Local MKV & Highlights
| Atalho dentro do jogo | Ação |
|---|---|
| **`L + R + ↑`** *(ou Capture 2x rápido)* | Iniciar / Parar gravação 720p Dual-Track MKV |
| **`L + R + →`** *(ou Capture 1x gravando)* | Marcar Highlight (`*_highlights.txt`) |
| **`L + R + ↓` (segurar 1,5s)** | Iniciar / Parar Live preparada |

Os vídeos ficam salvos em `sdmc:/videos/SwitchStudio/rec_YYYYMMDD_HHMMSS.mkv` (~48 MB/min com 2 trilhas a 30 fps, ~70 MB/min a 60 fps) e podem ser assistidos direto na aba **Gravações**!

### 3. 60 fps (opcional)
1. Na aba **Gravar**, mude **Quadros por Segundo** para **60 fps**.
2. **Reinicie o console.** O sistema só lê essa escolha ao ligar. Para voltar, escolha **30 fps** e reinicie.

Bom saber:
* A escolha muda o gravador do próprio sistema, então vale também para o botão Capture: o clipe fica com menos de 30 s e o Álbum mostra o dobro da duração.
* Jogos pesados podem ficar um pouco mais lentos. Jogos que rodam a 30 fps não ganham nada.
* Live a 60 fps pede uns 10 Mb/s de envio. A Twitch recomenda até 6 Mb/s, então lá 30 fps é mais seguro. Na única live a 60 fps medida em um console até agora, parte dos quadros se perdeu (média de uns 50 fps), então use 30 fps quando a live for importante.
* O app mexe só em três linhas de `/atmosphere/config/system_settings.ini` (e de `cfw_system_settings.ini`, se o seu pacote tiver) e guarda o original em `/config/switchstudio/`.
* A aba **Sistema** mostra os quadros por segundo e os quadros perdidos da última sessão. Os detalhes ficam em `/config/switchstudio/capture_report.log`.

### 4. Gravar Tudo (ligado de fábrica)
Não precisa configurar nada: depois do primeiro reinício, `L + R + ↑` também funciona no menu HOME, nos homebrews e nas configurações, e a gravação continua quando você abre ou fecha um jogo. Para gravar só os jogos, desligue **Gravar Tudo** na aba **Gravar** e reinicie.

Bom saber:
* **Tudo o que está na TV entra no vídeo e na live:** avisos, nomes de amigos e o que você digitar. Coloque a chave da live antes de começar.
* Os clipes de 30 segundos do botão Capture também passam a mostrar os menus.
* Funciona no sistema **23.5.0**. Em outra versão, a opção avisa que ainda não está disponível e o resto funciona como antes. Depois de atualizar o sistema, procure uma versão nova do SwitchStudio.
* Nada do sistema é modificado no disco. Dois arquivos pequenos em `/atmosphere/exefs_patches/SwitchStudio/` mudam poucas instruções na memória quando o console liga, e só nos programas exatos para os quais foram feitos. Se o console não ligar depois de copiá-los, apague essa pasta do cartão pelo PC.

---

## Problemas Comuns

* **A gravação não começa (LED de erro depois de uns 20 s):** a tela aberta não libera vídeo para o sistema. Com **Gravar Tudo** desligado ou indisponível, é o caso do menu HOME, de homebrews, de muitos ports e de jogos que bloqueiam o botão Capture. A aba **System** mostra o motivo da última parada.
* **O microfone de um headset sem fio (adaptador USB) não aparece:** se o `status.log` mostrar `REPLUG_HEADSET`, tire e recoloque o adaptador uma vez; o SwitchStudio já aprendeu onde fica o microfone dele. Fones Bluetooth não são suportados.
* **Outros homebrews fecham com o módulo ligado:** crie o arquivo vazio `sdmc:/config/switchstudio/no_usb_mitm.flag` e reinicie. Isso desliga só a parte do microfone USB; gravação e live continuam. Depois abra uma [issue](https://github.com/angekko/SwitchStudio/issues) dizendo se resolveu, com o `sdmc:/config/switchstudio/status.log` e o relatório mais recente de `sdmc:/atmosphere/crash_reports/`.

---

## Arquitetura & Segurança (Anti-Brick)

* **Consumo mínimo (~2,8 MiB de RAM total estática, mais 4 MiB a 60 fps se o console tiver folga; apenas Core 3):** roda isolado no núcleo de sistema (`Core 3`), preservando 100% dos núcleos 0–2 para o jogo.
* **Vídeo H.264 sem recodificação + AAC ultrarrápido:** reaproveita byte-a-byte o H.264 em hardware do `grc:d` e codifica o áudio mixado em **AAC-LC 48 kHz 128 kbps** via `vo-aacenc` em `< 1 ms` por bloco (~4,5% de CPU).
* **Fila com Áudio Prioritário (1 MiB, 2 MiB a 60 fps):** reserva 64 KiB exclusivos para áudio em oscilações de Wi-Fi + tolerância de 45s para telas de loading (`TCP_NODELAY`, buffer TCP de 128 KiB, chunks RTMP de 8 KiB).
* **Dead-Man's Switch (Proteção contra Bootloop):** grava `boot_pending.flag` ao iniciar e limpa após ~3s de estabilidade; se um boot falhar antes disso, o módulo entra automaticamente em **Modo Seguro** e desativa o `mitm.lst`.
* **Zero `fatalThrow` / Zero `diagAbort`:** auditado automaticamente no CI a cada build.

---

## Compilando do Código-Fonte

```bash
docker run --rm -v "$(pwd):/src" -w /src devkitpro/devkita64:latest bash -c "make test && make release"
```

Os arquivos prontos para o microSD são gerados em `release/sd/`.

---

## Créditos

* **Criado por:** [**angekko**](https://github.com/angekko)
* **Co-engenharia com IA:** desenvolvido em parceria com **Google Gemini (Antigravity)** na arquitetura de baixo nível, `usb:hs` MITM, DSP vocal, interface GPU OLED e streaming RTMP/RTMPS multi-plataforma.
* **Base Open-Source:** [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere), [devkitPro / libnx](https://github.com/switchbrew/libnx), [VisualOn AAC (`vo-aacenc`)](https://github.com/mstorsjo/vo-aacenc), [SDL2](https://www.libsdl.org/) e [FFmpeg](https://ffmpeg.org/).

## Licença

Distribuído sob a **GNU General Public License v3.0** — veja [LICENSE](LICENSE).
