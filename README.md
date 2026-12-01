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
| Gráficos | ⚠️ remendos no rosto do Kratos no menu, texturas piscando | ⚠️ igual |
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

### Problemas conhecidos

- Remendos (pedaços mais claros) no rosto do Kratos no menu do GoW, em alguns quadros.
- Texturas e letras que piscam em alguns quadros.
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
  debug_overlay.txt  (opcional) o painel de depuração desde o início
  hd_gow1.pack hd_gow2.pack  (opcional) as texturas HD do port Android (tools/build_hd_pack.py)
  shaders_x360.pack  os shaders do próprio jogo para o Xenos (tools/build_shader_pack.py): sem ele, os modelos usam
                   os shaders aproximados do port
```

O jogo grava `default.log` (ou `gow2.log`) na mesma pasta, com a memória livre e o que deu errado, se algo der.

### Ferramenta de depuração (gráficos e fps)

Um painel por cima do jogo com FPS, tempo do quadro (médio, mínimo e máximo), quanto dele é do jogo na CPU e quanto do
caminho de desenho, o envio à GPU, as malhas (e quantas usam os shaders do jogo), os desenhos 2D, os triângulos e o
modo de depuração.

| Controle | O quê |
|---|---|
| Back + LB | mostra / esconde o painel (`debug_overlay.txt` ao lado do XEX: aparece desde o início) |
| Back + RB | próximo modo |
| Back + X | modo anterior |

Modos: normal; shaders do jogo desligados; neblina desligada; nada desenhado (o limite da CPU do jogo); normais como
cor; sem mipmaps; sem desenhos aditivos; sem segundas passadas; tudo pelo caminho de CPU; magenta onde a superfície foi
restaurada; modelos com textura branca; luz plana. Com o painel visível, cada segundo vai uma linha com os números para
o `default.log` / `gow2.log`, e cada troca de modo também: dá para comparar os modos no console e trazer o log.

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

### Shaders do jogo

O port Android traduz cada programa de shader do Vita (GXP) para SPIR-V e guarda o cache no celular
(`/sdcard/God of War Collection/shaders/<hash>.spv`). `tools/spv2glsl.py` converte essas traduções em GLSL que o
compilador de shaders do xsdk (xost) aceita: desfaz o empacotamento de meia precisão dos registradores do USSE,
transforma a matemática de bits do índice dos ossos em aritmética e coloca os uniforms num bloco de vec4 (a palavra n do
buffer de uniforms do jogo é `u[n / 4]`). `tools/build_shader_pack.py` compila tudo para microcódigo do Xenos num pacote
só; 9768 dos 9853 shaders dos dois jogos compilam (as variantes `.pbr` são do port Android, não do jogo). O runtime
desenha os modelos com eles quando o pacote está ao lado do XEX, com os vértices do próprio jogo. É dado do jogo:
vai para o pendrive, nunca para o repositório.

```sh
adb pull "/sdcard/God of War Collection/shaders" spv
tools/build_shader_pack.py spv shaders_x360.pack --jobs 4
```

### Texturas HD

As texturas HD opcionais do port Android (o app as instala em `/sdcard/God of War Collection/data/texpack`,
decifradas com a chave da sua cópia do jogo) viram `hd_gow1.pack` e `hd_gow2.pack`: cada PNG reduzido a potência de 2
de no máximo 512 px, comprimido em DXT5 com mipmaps. O console escolhe a mesma textura que o port (chave FNV-1a 64 de
largura, altura, primeiros bytes e paleta), acerta o alfa pela textura original como o port faz e a usa no máximo com o
dobro do lado da original (ocupa na GPU o mesmo que a original em RGBA). O modo "texturas HD desligadas" do painel
compara.

```sh
adb pull "/sdcard/God of War Collection/data/texpack" texpack
tools/build_hd_pack.py texpack/gow1 hd_gow1.pack --jobs 4
tools/build_hd_pack.py texpack/gow2 hd_gow2.pack --jobs 4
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
