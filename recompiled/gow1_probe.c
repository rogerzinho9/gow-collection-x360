/* Etapa 1 (CPU): fatia ARM -> C ligada estaticamente no XEX, no formato da ABI arc do VitaRecompiler.
 *
 * 0x81016b18 e codigo REAL do gow1.self.elf (PCSA00126):
 *     movs r0, #0
 *     bx   lr
 *
 * As funcoes em 0x00010000..0x000100ff sao sequencias ARM SINTETICAS de teste (nao sao codigo do jogo).
 * Foram traduzidas a mao no mesmo estilo do recompilador para exercitar o que a funcao real nao exercita:
 * flags NZCV de uma soma, chamada direta (BL) e chamada indireta (BLX) resolvida pelo arc_func_table.
 * Nenhuma delas acessa memoria convidada nem chama imports/SVCs (isso e Etapa 2/3).
 *
 * As chaves da tabela guardam o bit Thumb e precisam estar em ordem crescente: arc_dispatch faz busca binaria. */
#include "arc.h"

/* Sintetica, Thumb, 0x00010000:
 *     adds r0, r0, r1
 *     bx   lr */
static void fn_00010000(arc_ctx *ctx)
{
	uint32_t a = ctx->r[0], b = ctx->r[1], res = a + b;
	ctx->r[0] = res;
	ctx->n = res >> 31;
	ctx->z = res == 0;
	ctx->c = res < a;
	ctx->v = ((a ^ res) & (b ^ res)) >> 31;
}

/* Sintetica, Thumb, 0x00010010 (chamada direta):
 *     mov  r5, lr            ; r5 (e nao r4): sem pilha nesta etapa, cada sintetica usa um registrador
 *     bl   0x00010000        ; r0 = r0 + r1
 *     adds r0, r0, #1
 *     bx   r5 */
static void fn_00010010(arc_ctx *ctx)
{
	ctx->r[5] = ctx->r[14];
	ctx->r[14] = 0x00010019u;
	fn_00010000(ctx);
	uint32_t a = ctx->r[0], res = a + 1u;
	ctx->r[0] = res;
	ctx->n = res >> 31;
	ctx->z = res == 0;
	ctx->c = res < a;
	ctx->v = (~a & res) >> 31;
	ctx->r[14] = ctx->r[5];
}

/* Sintetica, Thumb, 0x00010020 (chamada indireta pelo arc_func_table):
 *     mov  r4, lr
 *     blx  r2                ; r2 = endereco convidado com bit Thumb
 *     bx   r4 */
static void fn_00010020(arc_ctx *ctx)
{
	ctx->r[4] = ctx->r[14];
	uint32_t target = ctx->r[2];
	ctx->r[14] = 0x00010025u;
	arc_dispatch(ctx, target, 0x00010022u);
	ctx->r[14] = ctx->r[4];
}

/* Real, Thumb, gow1.self.elf 0x81016b18. */
static void fn_81016b18(arc_ctx *ctx)
{
	ctx->r[0] = 0;
	ctx->n = 0;
	ctx->z = 1;
}

const arc_func_entry arc_func_table[] = {
	{0x00010001u, fn_00010000, "synthetic_adds"},
	{0x00010011u, fn_00010010, "synthetic_bl"},
	{0x00010021u, fn_00010020, "synthetic_blx"},
	{0x81016b19u, fn_81016b18, "fn_81016b18"},
};
const unsigned arc_func_count = sizeof arc_func_table / sizeof arc_func_table[0];

const arc_segment arc_segments[] = {{0, 0, 0, 0}};
const unsigned arc_segment_count = 0;
const uint32_t arc_entry = 0x81016b19u;

const arc_module_info arc_module = {
	.name = "gow1.self.elf (cpu probe)",
	.module_start = 0x81016b19u,
	.module_stop = 0x81016b1bu,
	.link_base = 0x81000000u,
	.load_base = 0x81000000u,
};
