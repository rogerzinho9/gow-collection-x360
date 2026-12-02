# God of War Collection — port para Xbox 360

Port homebrew nativo para Xbox 360 do *God of War Collection* do PS Vita. O código ARM dos jogos é recompilado
estaticamente para C (VitaRecompiler/Nativ), compilado para o PowerPC do Xbox 360 (Xenon) e roda sobre um runtime que
reimplementa o sistema do Vita (kernel, arquivos, áudio NGS/ATRAC9, controles) e traduz o GXM para a GPU Xenos.
O `xsdk` gera um `.xex` sem assinatura: precisa de console RGH/JTAG.

**Nenhum arquivo do jogo está neste repositório.** Os módulos recompilados, as imagens `.img` e os dados (`exec/`,
`System.psarc`) vêm da sua própria cópia do jogo do Vita (PCSA00126).

## Estado atual

Os testes foram feitos no **X360 Mobile** (emulador de Xbox 360 baseado no Xenia, Android). O teste em console RGH/JTAG
real ainda está em andamento.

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
| Gráficos | ✅ rosto do Kratos no menu corrigido (não pisca mais); ⚠️ a névoa de luz do navio ainda oscila | ✅ em parte (menos testado) |
| Desempenho no celular (X360 Mobile) | ⚠️ 5–11 fps no gameplay, 20+ fps em menus | ⚠️ ~7 fps |
| Console Xbox 360 real | ❓ em teste | ❓ em teste |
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

- **Rosto do Kratos no menu do GoW:** não pisca mais nem tem remendos. A segunda luz dos modelos era gravada na posição
  errada dos parâmetros do shader e mudava de um desenho para o outro.
- **Queda do jogo depois de minutos:** o anel de vértices escrevia além do próprio fim.
- **Cutscenes:** preenchem a tela, sem as bordas pretas do vídeo original.

### Problemas conhecidos

- A névoa de luz da cascata, no navio do GoW, oscila em alguns quadros; não se sabe ainda se é do próprio jogo.
- No celular (X360 Mobile), o gameplay roda a 8–10 fps limitado pelo código do jogo emulado: sem desenhar nada ele
  chega a ~9,5 fps. O custo da renderização é só ~15% do quadro.
- Botões PlayStation ainda aparecem em alguns tutoriais e QTEs (os que vêm da fonte do jogo).
- Desempenho baixo no emulador do celular; no console real deve ser outro.

## Instalação no console (RGH/JTAG)

Uma pasta no pendrive ou no HD, como os outros jogos homebrew:

```
God Of War Collection/
  default.xex      menu da coleção + God of War
  gow2.xex         God of War II (o menu abre sozinho ao escolher o GoW II)
  cover.jpeg       capa
  eboot.img gow1.img gow2.img libc.img libfios2.img
  System.psarc
  exec/            dados dos jogos (do Vita)
  movies_x360/     as cutscenes convertidas (tools/convert_movies.sh): sem ela, os vídeos tocam pelo Bink, travando
  old_cores.txt    (opcional, vazio) threads nos núcleos como antes, para comparar o desempenho
  no_lazy_memory.txt (opcional, vazio) volta a entregar de uma vez toda a memória que o jogo reserva
  frameskip.txt    (opcional, vazio) volta ao passo de tempo original do jogo, que pula quadros quando está lento
```

O jogo grava `default.log` (ou `gow2.log`) na mesma pasta, com a memória livre e o que deu errado, se algo der.

A cada 5 segundos uma linha `gow: times:` traz fps, tempo do quadro, e o tempo ocupado e de espera das duas threads do jogo que correm lado a lado: a principal (lógica) e a Render (desenho).

## Build

Primeiro o SDK e a toolchain PowerPC, seguindo `../xsdk/docs/GETTING_STARTED.md` (aqui instalada em
`/home/roginho/Ports/tools/xsdk-gcc`). O nome da pasta do projeto termina com espaço e os flags de link do xsdk não
são citados, então o arquivo de toolchain precisa ser alcançado por um caminho sem espaço:

```sh
ln -sfn "$(realpath ../xsdk)" /home/roginho/Ports/xsdk_link
REC="$(realpath ../gow_recomp)"        # recompilação local: eboot/, libc/, libfios2/, gow1_linked/, gow2_linked/
COMMON=(-G Ninja -DCMAKE_TOOLCHAIN_FILE=/home/roginho/Ports/xsdk_link/cmake/xsdk.cmake
  -DXSDK_TOOLCHAIN=/home/roginho/Ports/tools/xsdk-gcc -DCMAKE_BUILD_TYPE=RelWithDebInfo
  -DGOW_MENU_RECOMP_DIR="$REC" -DGOW_GOW1_ENTRY=0x810983cc -DGOW_GOW2_ENTRY=0x810c7c30)
cmake -S . -B build-stage1 "${COMMON[@]}" -DGOW_LINK_GOW1=ON -DGOW_LINK_GOW2=OFF   # -> default.xex
cmake -S . -B build-gow2   "${COMMON[@]}" -DGOW_LINK_GOW1=OFF -DGOW_LINK_GOW2=ON   # -> gow2.xex
cmake --build build-stage1 && cmake --build build-gow2
```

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
