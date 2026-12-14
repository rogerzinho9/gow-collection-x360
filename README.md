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
| **God of War** | **~55%** | Menu da coleção, menus, cutscenes e gameplay funcionam; no console, jogado do navio até Atenas |
| **God of War II** | **~50%** | Inicia pelo menu da coleção, cutscenes e gameplay funcionam; no console, jogado de Rodes até os Corcéis do Tempo |

A porcentagem é uma estimativa de quanto do jogo funciona de ponta a ponta, não do código:

| Parte | GoW | GoW II |
|---|---|---|
| Boot, menu da coleção e troca entre os jogos | ✅ | ✅ |
| Menus do jogo (título, pausa, opções, Power-Up) | ✅ | ✅ (menos testado) |
| Cutscenes (vídeos Bink) com cores corretas | ✅ | ✅ |
| Cutscenes sem travar (vídeos convertidos para MPEG-1, `movies_x360/`) | ✅ | ✅ |
| Gameplay | ✅ testado do navio até Atenas | ✅ testado de Rodes até os Corcéis do Tempo |
| Áudio (música, vozes, efeitos) | ✅ | ✅ |
| Idioma: inglês, português do Brasil ou espanhol (tela de escolha ao iniciar) | ✅ | ✅ |
| Salvar o progresso | ✅ o save feito no console carrega | ✅ gravado no console |
| Controle e ícones de botões do Xbox (A/B/X/Y, LB/RB, tela de controles) | ✅ em parte | ✅ em parte |
| Gráficos no console | ✅ sem glitches; névoa correta | ✅ sem glitches; névoa correta |
| Desempenho no console ([medições](#velocidade-no-console)) | ⚠️ ~30 fps em cenas leves e médias; ~22–28 fps nas pesadas | ⚠️ ~30 fps em cenas leves e médias; ~22 fps nas pesadas |
| Desempenho no celular (X360 Mobile) | ⚠️ 17–20 fps em combate no navio | ⚠️ 13–18 fps em Rodes (~700 modelos) |
| Console Xbox 360 real | ✅ roda | ✅ roda |
| Jogo inteiro do começo ao fim | ❌ não testado | ❌ não testado |

### Velocidade no console

Medida num Xbox 360 real, pelas linhas `gow: times:` que o port grava a cada 5 segundos. O jogo tem o limite de 30 fps
do Vita. Cada linha traz a mediana de três épocas: builds de 10 e 11/12/2026 (308 medições), build de 13/12 (1.433) e
build atual, jogado em 14/12 (434). Entre parênteses, a faixa em que ficam 80% das medições do build atual; "modelos"
são os desenhos 3D por quadro.

| Cena | God of War | God of War II |
|---|---|---|
| Leve (100–300 modelos: menus, salas pequenas) | 30,0 → 30,0 → 30,0 fps (29,9–30,1) | 30,0 → 30,0 → 30,0 fps (29,5–30,1) |
| Média (300–600) | 21,0 → 30,0 → 30,0 fps (27,9–30,2) | 29,6 → 29,9 → 30,0 fps (25,8–30,2) |
| Pesada (600–800) | 18,2 → 25,1 → 28,2 fps (25,2–30,2) | 19,8 → 24,7 → 22,2 fps (18,2–28,7) |
| Muito pesada (800+) | 17,4 → 22,9 → 21,9 fps (20,0–27,3) | 16,9 → 22,1 → 22,1 fps (19,7–23,6) |

Para comparar: em 1º/12/2026 o combate do God of War II rodava a 8–10 fps no console. As sessões não passam pelas mesmas
cenas, então diferenças pequenas não dizem muito, e o build atual tem poucas medições de cenas pesadas (67 no God of War
e 23 no II). O build de 13/12 ainda prendia as cenas pesadas em 25 fps; o atual não tem essa trava.

### Mudanças no framerate

- **Código do jogo reescrito para o processador do Xbox** (build de 13/12/2026). As funções
  recompiladas passavam todos os registradores pela memória a cada chamada, o que o Xenon paga com dezenas de ciclos
  por leitura. Agora os argumentos e resultados vão em registradores, as comparações viram comparações diretas e os
  salvamentos desnecessários na pilha saíram. Num arquivo grande do God of War II, de 358.618 para cerca de 126.000
  instruções; o XEX do jogo caiu de 38 para 18 MB.
- **Menos trabalho por desenho.** O formato dos vértices e os shaders de cada programa são resolvidos uma vez, e não a
  cada desenho; modelos desenhados pelos shaders do jogo pulam a preparação do caminho emulado.
  Com as duas mudanças, no X360 Mobile, na mesma cena: no God of War I o processo principal foi de 37–42 para ~25 ms
  por quadro e o desenho de 23–33 para 12–14 ms; no II, de ~45 para ~27 ms e de ~19 para ~14 ms. Lá os fps não mudam,
  porque o celular passa a esperar pela GPU; no console, onde essa espera é zero, o ganho está na tabela acima.
- **Menu do God of War II sem a parada ao abrir.** O primeiro desenho 3D lia do pendrive o pacote de shaders inteiro
  (3,8 s parado), e o primeiro texto, a fonte (~1 s). Os dois agora são lidos em segundo plano desde o início, em
  blocos grandes. Confirmado no console: os shaders ficam prontos em 0,9 s, sem parar o jogo.
- **Log em segundo plano.** Cada linha era gravada no pendrive pela própria thread do jogo, o que custava alguns
  milissegundos justamente quando algo novo aparecia na cena.
- **Locks do jogo mais baratos.** Travar e destravar sem disputa não acorda mais a fila nem consulta oito variáveis de
  thread (2 a 6% da thread principal, por volta de mil chamadas por quadro).
- **Texturas e parâmetros.** Níveis de mip calculados dois canais por vez, parâmetros de shader copiados em bloco.
- **30 fps como alvo em todas as cenas**: a trava de 25 fps das cenas pesadas saiu.
- **O desenho escolhe o núcleo mais rápido.** Nas cenas acima de 35 ms por quadro, o jogo mede o desenho na thread
  Render e numa thread própria em outros núcleos, e fica com o que for mais rápido naquele console. No console, nas
  cenas acima de 600 modelos, a thread própria rendeu 25,9 fps contra 21,7 na Render no God of War, e 22,4 contra 19,8 no
  II (este com só 3 medições na Render). A troca ainda demora a acontecer.

### God of War

Capturas dos dois jogos no X360 Mobile, em português (12 e 13/12/2026).

| | |
|---|---|
| ![Menu](docs/screenshots/gow1_menu.jpg) | ![Atenas](docs/screenshots/gow1_atenas.jpg) |
| ![Altar, com o aviso RT](docs/screenshots/gow1_altar.jpg) | ![Kratos diante de um baú](docs/screenshots/gow1_bau.jpg) |

### God of War II

| | |
|---|---|
| ![Menu](docs/screenshots/gow2_menu.jpg) | ![Rodes](docs/screenshots/gow2_rodes.jpg) |
| ![Combate em Rodes](docs/screenshots/gow2_combate_1.jpg) | ![Combate em Rodes](docs/screenshots/gow2_combate_2.jpg) |

### Corrigido recentemente

- **Salvar no GoW II:** depois de aceitar salvar, o jogo pergunta "Create new God of War II file?" com **No** já marcado;
  apertar A duas vezes cancelava sem aviso. Agora o port responde Yes e o jogo vai direto à lista de saves.
- **Tutorial do GoW II:** "Ataque Leve" mostrava B; agora mostra X (o jogo desenha esse quadrado em vermelho).
- **Data dos saves** (apareciam como 1905): a conversão de data e a data dos arquivos foram corrigidas.
- **Espanhol:** terceira bandeira na tela de idioma. São os textos, menus e vozes oficiais da edição americana
  (En/Fr/Es): o jogo os carrega sozinho quando o sistema responde "espanhol". As cópias em `es/` trocam os nomes de
  botão do PlayStation pelos do Xbox e corrigem os textos do God of War I, que perdiam letras depois dos acentos.
- **Português do Brasil:** ao ligar, uma tela com as bandeiras dos EUA, do Brasil e da Espanha escolhe o idioma
  (direcional e A).
  Em português, aviso de saúde, menus, legendas, tutoriais e textos dos dois jogos vêm da tradução da versão Android,
  aplicada por ferramentas deste repositório (`tools/make_translation.py`, `tools/flp_labels.py`,
  `tools/make_font_ptbr.py`) a cópias dos arquivos do jogo em `pt-BR/`. A fonte ganhou `ã` e `õ`, e as maiúsculas
  acentuadas aparecem como versaletes acentuadas (`VOCê`), porque na fonte do jogo as maiúsculas acentuadas são ícones
  de botão. A escolha fica em `language.txt` e passa para o `gow2.xex`.
- **Controles como no PS2:** o port se apresenta ao jogo como um PS TV, que tem L2/R2/L3/R3 próprios e não usa os
  painéis de toque: LB defender, RB agarrar/interagir, LT magia, RT abrir baús, portas e mecanismos, LS + RS Fúria
  dos Deuses. No GoW II o RT também interage, como no GoW I. Os ícones dos menus aparecem como botões do Xbox. `handheld.txt` ao lado do XEX volta ao modo do Vita.
- **Cutscenes mais fluidas e nítidas:** o MPEG é decodificado numa thread própria, alguns quadros à frente, e enviado
  à GPU já pronto (antes caía para ~18 fps no console). Durante os vídeos, a imagem é ampliada para a tela com filtro
  bicúbico e um leve realce de nitidez, em vez do bilinear.
- **Velocidade do jogo equilibrada:** o passo de simulação acompanha o tempo real em passos de 1/30 e 1/20 s
  alternados e suavizados, sem saltos bruscos de velocidade em combate (`fixed_step.txt`: passo fixo de 1/30 s;
  `real_step.txt`: o passo original do jogo).
- **Queda do GoW II no console:** uma otimização de chamadas de função regravava valores antigos nos registradores
  depois de alguns saltos internos, e o interpretador de scripts lia um nome nulo. Agora ela vale só para chamadas
  normais; conferido com 1,7 bilhão de registradores verificados num build de teste no PC.
- **Baús, altares de save e inimigos que não apareciam:** a análise do código cortava em dois algumas funções dos dois
  jogos, e a segunda metade perdia o endereço de retorno. Com isso, objetos criados pela fase ficavam sem tipo: no GoW II
  os baús e o altar não existiam, nem o aviso do botão. `tools/join_functions.py` junta essas funções antes de gerar o
  código. No teste no PC, o baú abre, o altar grava e o save volta no altar; no GoW I, o jogo segue depois dos dois
  ciclopes com bolas de ferro de Atenas até a área seguinte.
- **Ícone da Fúria:** o desenho do medidor não recebe mais o botão B por cima.
- **Botões dos quick time events:** A, B, X e Y aparecem animados (apertando) sobre o disco de pedra do jogo, e o B
  também gira. O círculo 3D que flutua na cena (as mulheres do barco, inimigos prontos para o golpe final) virou um B. O "aperte sem parar" segue o ritmo do jogo, e as teclas L1, R1, L2 e R2
  viram LB, RB, LT e RT também nas mensagens. O analógico e as setas continuam com o desenho do jogo.
- **Aviso de interagir do God of War I:** baús, portas e altares mostram a tecla RT inteira, sem restos do R2.
- **Olhar da Medusa e inimigos que sumiam:** ao petrificar, o jogo troca os shaders do inimigo, e 1152 shaders de
  personagens liam as matrizes dos ossos duas palavras antes do lugar: o modelo sumia ou se esticava em linhas.
  Corrigido em `tools/spv2glsl.py` e visto no X360 Mobile; no console, os shaders corrigidos já rodaram. Um `shaders_x360.pack` antigo precisa ser refeito.
- **Linhas do jogo:** os desenhos feitos de linhas, antes deixados de fora, agora aparecem.
- **Magia do God of War I:** durante a Fúria de Poseidon a tela ficava alaranjada. O jogo troca a névoa por uma que
  subtrai cor, e o port a somava; agora o cenário escurece e os raios o iluminam.
- **Memória da GPU:** a reserva de texturas e malhas passou de 64 para 80 MiB. Ela enchia nas lutas e nas magias e
  descartava centenas de itens de uma vez. Ainda sem medição no console.
- **Glitches gráficos e névoa:** no console não aparecem mais. As piscadas que restam acontecem só no X360 Mobile.
- **Desempenho:** sem frameskip, threads do jogo distribuídas nos três núcleos, memória do jogo
  numa janela linear, chamadas de função mais baratas e vértices copiados para a GPU 8 bytes por vez.

- **Rosto do Kratos no menu do GoW:** não pisca mais nem tem remendos. A segunda luz dos modelos era gravada na posição
  errada dos parâmetros do shader e mudava de um desenho para o outro.
- **Queda do jogo depois de minutos:** o anel de vértices escrevia além do próprio fim.
- **Cutscenes:** preenchem a tela, sem as bordas pretas do vídeo original.

### Problemas conhecidos

- **As cenas pesadas ainda não chegam a 30 fps.** Acima de 600 modelos a thread Render leva 35–46 ms por
  quadro no console, e 30 fps pedem 33 ms. Com o desenho em thread própria, o limite passa a ser a lógica do jogo
  (thread principal): 30–42 ms, mais no God of War II.
- Piscadas de alguns modelos só no X360 Mobile.
- Mensagem `SndStreamBufferLocationTracker full` no log de áudio do GoW II.
- **Datas dos saves:** vêm do relógio do Xbox. Com o relógio do console errado (sem bateria ele volta a 2005), os saves
  saem com a data errada: acerte a hora nas configurações do sistema.
- No GoW II em português, o "Espartano" da escolha de dificuldade encosta no "(Normal)" ao lado quando selecionado (o
  menu tem colunas fixas para o nome em inglês, mais curto).

## Instalação no console (RGH/JTAG)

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
  pt-BR/           a tradução (ver "Tradução"): System.psarc, exec/gow1_psp2_SCEA.psarc, exec/gow2_psp2_SCEA.psarc,
                   xbox_font_gow1.bin, xbox_font_gow2.bin; sem ela, o português usa os arquivos em inglês
  es/              o espanhol (ver "Tradução"): exec/gow1_psp2_SCEA.psarc, exec/gow2_psp2_SCEA.psarc; sem ela, o
                   espanhol usa os textos originais do jogo, com os nomes de botão do PlayStation
  language.txt     (criado pelo jogo) o idioma escolhido: en, pt-BR ou es
  handheld.txt     (opcional, vazio) controles do Vita (L/R e painéis de toque) em vez dos do PS TV / PS2
  movies_x360/     as cutscenes convertidas (tools/convert_movies.sh): sem ela, os vídeos tocam pelo Bink, travando
  draw_thread.txt  (opcional) fixa onde o desenho roda, em vez de o jogo escolher: "0" na thread Render, "1", "3" ou
                   "5" numa thread própria nessa thread do processador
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
- CMake ≥ 3.20, Ninja e Python 3.
- Uns 100 GB livres e paciência: cada XEX leva ~45 min para compilar do zero (o código recompilado tem milhões de linhas).

### 2. Entradas locais

```
../xsdk/          o SDK
../gow_recomp/    a recompilação do jogo: eboot/, libc/, libfios2/, gow1_linked/, gow2_linked/, img/
```

O C de cada jogo sai do `recomp.py` do Nativ, depois de juntar as funções que a análise cortou em dois (sem isso, os
baús e os altares do GoW II não aparecem):

```sh
python3 tools/join_functions.py ../gow_recomp/gow2_linked/gow2.data.json ../gow_recomp/gow2_linked/gow2.joined.json
python3 <nativ>/recompiler/recomp.py gow2.joined.json gow2.c --split 16 --module gow2
python3 tools/namespace_module.py gow2_ ...     # o mesmo para o gow1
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
(protocolo reduzido de chamadas), `tools/call_registers.py` (chamadas por registradores), `tools/flags.py`
(comparações diretas), `tools/neon_locals.py` e `tools/recomp_hooks.py` (trechos trocados por código nativo
ou por correções) antes de compilar.

### 4. Montar a pasta do jogo

Copie os dois XEX e os dados para uma pasta com o layout de "Instalação no console" acima: `default.xex`, `gow2.xex`, as
imagens `*.img` e `System.psarc` da recompilação, `exec/` do jogo decriptado, `shaders_x360.pack`, as fontes
`xbox_font_*.bin` e `movies_x360/` (ver Cutscenes).

### Tradução (português do Brasil)

Os textos vêm da tradução da versão ps2 (`games/gow/traducoes/pt-BR/fontes/` daquele projeto: `gow1.txt`,
`gow2.txt`, `rotulos_gow1.tsv`). As ferramentas daqui gravam cópias traduzidas dos arquivos do jogo, que vão para
`pt-BR/` no pendrive e nunca para o repositório:

```sh
F=.../traducoes/pt-BR/fontes; O=pt-BR
tools/make_translation.py gow1 gow_decrypted/exec/gow1_psp2_SCEA.psarc $F/gow1.txt $O/exec/gow1_psp2_SCEA.psarc $F/rotulos_gow1.tsv tools/rotulos_gow1_extra.tsv
tools/make_translation.py gow2 gow_decrypted/exec/gow2_psp2_SCEA.psarc $F/gow2.txt $O/exec/gow2_psp2_SCEA.psarc \
    tools/mensagens_gow2_extra.txt
tools/make_translation.py system System.psarc $O/System.psarc      # o aviso de saúde
tools/make_font_ptbr.py xbox_font_gow1.bin $O/xbox_font_gow1.bin   # ã e õ na fonte
tools/make_font_ptbr.py xbox_font_gow2.bin $O/xbox_font_gow2.bin
```

Nas fontes do Xbox (as de fora e as de `pt-BR/`), o `[R2Button]` das mensagens ("Aperte e segure [R2Button] para abrir
baús") sai com o LB da fonte do port Android; o R2 do PS TV fica no RT. Para trocar, em cada uma:
`tools/make_font_r2.py xbox_font_gowN.bin xbox_font_gowN.bin`.

### Espanhol

A edição americana (En/Fr/Es) já traz o espanhol oficial. Estas cópias vão para `es/exec/` no pendrive e nunca para o
repositório:

```sh
tools/make_translation.py es gow1 gow_decrypted/exec/gow1_psp2_SCEA.psarc es/exec/gow1_psp2_SCEA.psarc
tools/make_translation.py es gow2 gow_decrypted/exec/gow2_psp2_SCEA.psarc es/exec/gow2_psp2_SCEA.psarc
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
