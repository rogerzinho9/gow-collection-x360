# God of War Collection — port para Xbox 360

Port homebrew nativo para Xbox 360 do *God of War Collection* do PS Vita. O código ARM dos jogos é recompilado
estaticamente para C (VitaRecompiler/Nativ), compilado para o PowerPC do Xbox 360 (Xenon) e roda sobre um runtime que
reimplementa o sistema do Vita (kernel, arquivos, áudio NGS/ATRAC9, controles) e traduz o GXM para a GPU Xenos.
O `xsdk` gera um `.xex` sem assinatura: precisa de console RGH/JTAG.

**Nenhum arquivo do jogo está neste repositório.** Os módulos recompilados, as imagens `.img` e os dados (`exec/`,
`System.psarc`) vêm da sua própria cópia do jogo do Vita (PCSA00126).

## Estado atual

Os dois jogos rodam no **console Xbox 360 RGH/JTAG real** e no **X360 Mobile** (emulador baseado no Xenia, Android).
No console, os gráficos aparecem corretos, inclusive a névoa.

| | Jogável (estimativa) | Situação |
|---|---|---|
| **God of War** | **~55%** | Menu da coleção, menus, cutscenes e gameplay funcionam; dá para jogar o navio do começo |
| **God of War II** | **~35%** | Inicia pelo menu da coleção, cutscenes e gameplay da primeira fase (Rodes) funcionam |

A porcentagem é uma estimativa de quanto do jogo funciona de ponta a ponta, não do código:

| Parte | GoW | GoW II |
|---|---|---|
| Boot, menu da coleção e troca entre os jogos | ✅ | ✅ |
| Menus do jogo (título, pausa, opções, Power-Up) | ✅ | ✅ (menos testado) |
| Cutscenes (vídeos Bink) com cores corretas | ✅ | ✅ |
| Cutscenes sem travar (vídeos convertidos para MPEG-1, `movies_x360/`) | ✅ | ✅ |
| Gameplay | ✅ primeira fase testada | ✅ primeira fase testada |
| Áudio (música, vozes, efeitos) | ✅ | ✅ |
| Controle e ícones de botões do Xbox (A/B/X/Y, LB/RB, tela de controles) | ✅ em parte | ✅ em parte |
| Gráficos no console | ✅ sem glitches; névoa correta | ✅ sem glitches; névoa correta |
| Desempenho no console | ❓ gameplay ainda não medido | ⚠️ 17–19 fps no começo de Rodes; 10–13 fps em cenas com 700–800+ modelos |
| Desempenho no celular (X360 Mobile) | ⚠️ 14–19 fps em combate no navio | ⚠️ 14–18 fps em Rodes (~700 modelos) |
| Console Xbox 360 real | ✅ roda | ✅ roda (ver tela branca abaixo) |
| Jogo inteiro do começo ao fim | ❌ não testado | ❌ não testado |

### God of War

| | |
|---|---|
| ![Menu](docs/screenshots/gow1_menu.jpg) | ![Cutscene](docs/screenshots/gow1_cutscene.jpg) |
| ![Gameplay](docs/screenshots/gow1_gameplay_14.jpg) | ![Gameplay](docs/screenshots/gow1_gameplay_30.jpg) |
| ![Gameplay](docs/screenshots/gow1_gameplay_45.jpg) | ![Power-Up](docs/screenshots/gow1_powerup.jpg) |

### God of War II

| | |
|---|---|
| ![Menu](docs/screenshots/gow2_menu.jpg) | ![Carregando](docs/screenshots/gow2_loading.jpg) |
| ![Gameplay](docs/screenshots/gow2_gameplay_1.jpg) | ![Gameplay](docs/screenshots/gow2_gameplay_3.jpg) |
| ![Gameplay](docs/screenshots/gow2_gameplay_4.jpg) | |

### Corrigido recentemente

- **Queda do GoW II no console:** uma otimização de chamadas de função regravava valores antigos nos registradores
  depois de alguns saltos internos, e o interpretador de scripts lia um nome nulo. Agora ela vale só para chamadas
  normais; conferido com 1,7 bilhão de registradores verificados num build de teste no PC.
- **Glitches gráficos e névoa:** no console não aparecem mais. As piscadas que restam acontecem só no X360 Mobile.
- **Desempenho:** sem frameskip (passo fixo de 30 fps), threads do jogo distribuídas nos três núcleos, memória do jogo
  numa janela linear, chamadas de função mais baratas e vértices copiados para a GPU 8 bytes por vez.

- **Rosto do Kratos no menu do GoW:** não pisca mais nem tem remendos. A segunda luz dos modelos era gravada na posição
  errada dos parâmetros do shader e mudava de um desenho para o outro.
- **Queda do jogo depois de minutos:** o anel de vértices escrevia além do próprio fim.
- **Cutscenes:** preenchem a tela, sem as bordas pretas do vídeo original.

### Problemas conhecidos

- **Ainda não chega a 30 fps.** Como o passo é fixo, abaixo de 30 fps o jogo anda mais devagar em vez de pular quadros.
  No console, o gargalo é a lógica do jogo (thread principal, 53–59 ms por quadro); o desenho cabe no tempo. Para 30 fps
  a lógica precisa ficar cerca de 2× mais rápida: é o próximo trabalho.
- **Escada do GoW II (console):** a tela branca foi corrigida (o efeito de céu SkyboxBloom); logo depois o script da fase
  procura um objeto sem nome e o jogo caía. Agora a busca responde "não encontrado" e registra
  `gow: object lookup without a name` no log; falta confirmar no console e achar a causa.
- Piscadas de alguns modelos só no X360 Mobile.
- Mensagem `SndStreamBufferLocationTracker full` no log de áudio do GoW II.
- O salvamento ainda não está implementado.
- Botões PlayStation ainda aparecem em alguns tutoriais e QTEs (os que vêm da fonte do jogo).

## Instalação no console (RGH/JTAG)

Há duas formas. As duas usam os mesmos arquivos.

### Pacote GOD (instalado, aparece no dashboard e no Aurora)

O pacote Games on Demand é o formato de instalação do próprio Xbox 360: o jogo vira um "disco" dividido em partes de
~170 MB (o jogo todo tem ~5,3 GB, acima do limite de 4 GB por arquivo do FAT32 e do HD do console). Gerado pelo
`tools/make_god.py` (ver Build), fica assim:

```
Content/0000000000000000/47574331/00007000/
  00000000          cabeçalho (nome, ícone, hashes)
  00000000.data/    Data0000 ... Data00NN
```

Copie a pasta `Content` para a raiz do HD do console (`Hdd1:\`) ou de um pendrive, e o jogo aparece em "Jogos" no
dashboard e no Aurora/FSD (pode ser preciso mandar o Aurora escanear de novo). Instalado assim, a pasta do jogo é só de
leitura: o log vai para a raiz do HD (`Hdd1:\default.log`, `gow1.log`, `gow2.log`).

### Pasta (para testes)

Uma pasta no pendrive ou no HD, como os outros jogos homebrew, aberta pelo `default.xex`:

```
God Of War Collection/
  default.xex      menu da coleção + God of War
  gow2.xex         God of War II (o menu abre sozinho ao escolher o GoW II)
  cover.jpeg       capa
  eboot.img gow1.img gow2.img libc.img libfios2.img
  System.psarc
  shaders_x360.pack
  xbox_font_gow1.bin xbox_font_gow2.bin
  exec/            dados dos jogos (do Vita)
  movies_x360/     as cutscenes convertidas (tools/convert_movies.sh): sem ela, os vídeos tocam pelo Bink, travando
  old_cores.txt    (opcional, vazio) threads nos núcleos como antes, para comparar o desempenho
  no_lazy_memory.txt (opcional, vazio) volta a entregar de uma vez toda a memória que o jogo reserva
  frameskip.txt    (opcional, vazio) volta ao passo de tempo original do jogo, que pula quadros quando está lento
```

O jogo grava o log na mesma pasta: `default.log` (menu da coleção), `gow1.log` e `gow2.log`, com a memória livre e o
que deu errado, se algo der. A cada 5 segundos uma linha `gow: times:` traz fps, tempo do quadro, e o tempo ocupado e de
espera das duas threads do jogo que correm lado a lado: a principal (lógica) e a Render (desenho). Esperas acima de
40 ms aparecem como `gow: long wait:`.

## Build

Nada do jogo vem neste repositório: o código recompilado, os dados, os shaders convertidos e as cutscenes são gerados
localmente a partir da sua cópia do God of War Collection do Vita (PCSA00126) e nunca devem ser publicados.

### 1. Ferramentas

- O SDK [xsdk](../xsdk) e a toolchain PowerPC dele (`powerpc-xsdk-elf-gcc`), seguindo `xsdk/docs/GETTING_STARTED.md`.
- CMake ≥ 3.20, Ninja e Python 3 (com Pillow, opcional, para o ícone do pacote GOD).
- Uns 100 GB livres e paciência: cada XEX leva ~45 min para compilar do zero (o código recompilado tem milhões de linhas).

### 2. Entradas locais

```
../xsdk/          o SDK
../gow_recomp/    a recompilação do jogo: eboot/, libc/, libfios2/, gow1_linked/, gow2_linked/, img/
```

### 3. Compilar os dois XEX

O caminho do arquivo de toolchain não pode ter espaços (os flags de link do xsdk não são citados); se a pasta do
projeto tiver, use um link:

```sh
ln -sfn "$(realpath ../xsdk)" ~/xsdk_link
TC=/caminho/da/toolchain                 # a pasta com bin/powerpc-xsdk-elf-gcc
REC="$(realpath ../gow_recomp)"
COMMON=(-G Ninja -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk_link/cmake/xsdk.cmake -DXSDK_TOOLCHAIN="$TC"
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGOW_MENU_RECOMP_DIR="$REC"
  -DGOW_GOW1_ENTRY=0x810983cc -DGOW_GOW2_ENTRY=0x810c7c30)
cmake -S . -B build-stage1 "${COMMON[@]}" -DGOW_LINK_GOW1=ON -DGOW_LINK_GOW2=OFF   # -> default.xex
cmake -S . -B build-gow2   "${COMMON[@]}" -DGOW_LINK_GOW1=OFF -DGOW_LINK_GOW2=ON   # -> gow2.xex
cmake --build build-stage1 -j2 && cmake --build build-gow2 -j2
```

Saídas: `build-stage1/gow_collection.xex` (vira `default.xex`) e `build-gow2/gow_collection.xex` (vira `gow2.xex`).
O código gerado passa por `tools/vfp_big_endian.py` (registradores VFP no big-endian), `tools/call_protocol.py`
(protocolo reduzido de chamadas), `tools/neon_locals.py` e `tools/recomp_hooks.py` (trechos trocados por código nativo
ou por correções) antes de compilar.

### 4. Montar a pasta do jogo

Copie os dois XEX e os dados para uma pasta com o layout de "Pasta (para testes)" acima: `default.xex`, `gow2.xex`, as
imagens `*.img` e `System.psarc` da recompilação, `exec/` do jogo decriptado, `shaders_x360.pack`, as fontes
`xbox_font_*.bin` e `movies_x360/` (ver Cutscenes).

### 5. Gerar o pacote GOD

```sh
python3 tools/make_god.py "<pasta do jogo>" <saída> --icon assets/xbox_ui/cover.jpg
python3 tools/check_god.py <saída>/47574331/00007000/00000000 "<pasta do jogo>"
```

O `make_god.py` monta a imagem de disco (XDVDFS) direto dos arquivos, sem gravar uma imagem inteira em disco, e a corta
nas partes do GOD com as listas de hash e o cabeçalho LIVE, como o [iso2god](https://github.com/iliazeus/iso2god-rs)
(MIT). Logs (`*.log`) ficam de fora. O `check_god.py` confere todos os hashes, remonta a imagem e compara cada arquivo
com o original. A pasta `<saída>` é a que vai em `Content/0000000000000000/` no console.

### Cutscenes

O Bink 2 recompilado decodifica uns 3 quadros por segundo no console, então as cutscenes são convertidas uma vez para
MPEG-1 (tocadas por `runtime/vita/movie.c` com pl_mpeg; o Bink continua com o tempo e o som). A conversão usa o build
x86 de teste (`host_test/`): o próprio Bink do jogo decodifica cada quadro e o ffmpeg codifica. São 114 vídeos, 2,1 GB,
cerca de 4 horas com 3 em paralelo. A saída é dado do jogo: vai para o pendrive, nunca para o repositório.

```sh
tools/convert_movies.sh host_test/menu gow_recomp/img gow_decrypted movies_x360 3
```

Os dois jogos ficam em XEXs separados porque o console dá 480 MB ao título: um XEX com os dois tinha 80 MB de
código, e com o que os jogos reservam ao iniciar a memória acabava.

## Estrutura

| Pasta | Responsabilidade |
|---|---|
| `runtime/recompiler/` | ABI dos módulos recompilados, helpers do código gerado (big-endian) |
| `runtime/vita/` | Runtime do Vita: kernel, threads, arquivos, NGS/ATRAC9, GXM (`gxm_soft.c`) |
| `graphics/xenos/` | GPU Xenos: buffers, texturas, render targets, shaders (`gxm_gpu.c`, `shaders/`) |
| `platform/xbox360/` | Ciclo de vida do título, controle |
| `memory/` | Espaço de endereços do Vita e heap |
| `games/gow1/`, `games/gow2/` | Perfis de cada jogo |
| `assets/xbox_ui/` | Arte dos botões do Xbox, tela de controles e capa |
| `tools/` | Conversão para big-endian, geração de arte e do banco de dados do título |
