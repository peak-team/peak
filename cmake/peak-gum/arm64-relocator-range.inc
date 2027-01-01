/* Helpers for the small, hash-pinned can_relocate source insertion. Original
 * addresses stay in Gum's worklists; readable copies are only decoder input. */
typedef struct {
  const guint8 * start;
  guint8 * bytes;
  gsize size;
} PeakArm64CodeRead;

static guint
peak_arm64_readable_prefix (gpointer address, guint minimum)
{
  gsize size = 0;
  guint requested = MAX (minimum, 4);
  guint8 * bytes;
  if (requested > G_MAXUINT - 3) return 0;
  requested = (requested + 3) & ~3u;
  bytes = gum_memory_read (address, requested, &size);
  if (bytes == NULL) return 0;
  g_free (bytes);
  return size & ~((gsize) 3);
}

static void
peak_arm64_begin_code_read (PeakArm64CodeRead * read, const guint8 * address,
                            gsize remaining)
{
  g_free (read->bytes);
  read->start = address;
  read->size = 0;
  read->bytes = remaining >= 4 ? gum_memory_read (address, remaining,
      &read->size) : NULL;
}

static gboolean
peak_arm64_read_instruction (PeakArm64CodeRead * read, csh capstone,
                             const guint8 ** code, size_t * remaining,
                             uint64_t * address, cs_insn * insn)
{
  const guint8 * cursor;
  size_t available;
  gsize offset;
  if (*remaining < 4) return FALSE;
  offset = GPOINTER_TO_SIZE (*code) - GPOINTER_TO_SIZE (read->start);
  if (read->bytes == NULL || offset > read->size || read->size - offset < 4) {
    /* Branch roots often share a readable window. Refill only on a miss. */
    peak_arm64_begin_code_read (read, *code, *remaining);
    offset = 0;
    if (read->bytes == NULL || read->size < 4) return FALSE;
  }
  cursor = read->bytes + offset;
  available = 4;
  if (!cs_disasm_iter (capstone, &cursor, &available, address, insn) ||
      insn->size != 4) return FALSE;
  *code += 4;
  *remaining -= 4;
  return TRUE;
}

static gpointer
peak_arm64_prefix_branch_target (const cs_insn * insn)
{
  const cs_arm64 * detail = &insn->detail->arm64;
  guint operand;
  switch (insn->id) {
    case ARM64_INS_B: operand = 0; break;
    case ARM64_INS_CBZ: case ARM64_INS_CBNZ: operand = 1; break;
    case ARM64_INS_TBZ: case ARM64_INS_TBNZ: operand = 2; break;
    default: return NULL;
  }
  if (detail->op_count <= operand ||
      detail->operands[operand].type != ARM64_OP_IMM) return NULL;
  return GSIZE_TO_POINTER (detail->operands[operand].imm);
}

static gboolean
peak_arm64_prefix_has_roots (const GumArm64Relocator * relocator, guint n)
{
  guint i;
  for (i = 0; i != MIN (n, 16) / 4; i++)
    if (peak_arm64_prefix_branch_target (relocator->input_insns[i]) != NULL)
      return TRUE;
  return FALSE;
}

static void
peak_arm64_queue_prefix_roots (const GumArm64Relocator * relocator, guint n,
                               GHashTable * checked, GHashTable * queued)
{
  guint i;
  for (i = 0; i != MIN (n, 16) / 4; i++) {
    gpointer target = peak_arm64_prefix_branch_target (relocator->input_insns[i]);
    if (target != NULL && !g_hash_table_contains (checked, target))
      g_hash_table_add (queued, target);
  }
}

/* A literal LDR/LDRSW is rewritten to the original absolute memory address.
 * Reject replacement spans that overlap its data, including known literal
 * reads in blocks the bounded branch walker already decodes. An ADR/ADRP
 * computes an address rather than loading data. */
static guint
peak_arm64_limit_literal (const cs_insn * insn, guintptr entry, guint limit)
{
  const cs_arm64 * detail = &insn->detail->arm64;
  guint width = 0;
  guintptr target;
  arm64_reg reg;

  if ((insn->id != ARM64_INS_LDR && insn->id != ARM64_INS_LDRSW) ||
      detail->op_count < 2 || detail->operands[1].type != ARM64_OP_IMM)
    return limit;
  reg = detail->operands[0].reg;
  if (insn->id == ARM64_INS_LDRSW || reg == ARM64_REG_WZR ||
      (reg >= ARM64_REG_W0 && reg <= ARM64_REG_W30) ||
      (reg >= ARM64_REG_S0 && reg <= ARM64_REG_S31))
    width = 4;
  else if (reg == ARM64_REG_XZR || reg == ARM64_REG_X29 ||
      reg == ARM64_REG_X30 || (reg >= ARM64_REG_X0 && reg <= ARM64_REG_X28) ||
      (reg >= ARM64_REG_D0 && reg <= ARM64_REG_D31))
    width = 8;
  else if (reg >= ARM64_REG_Q0 && reg <= ARM64_REG_Q31)
    width = 16;

  target = (guintptr) detail->operands[1].imm;
  if (target >= entry)
    return target - entry < limit ? (guint) (target - entry) & ~3u : limit;
  return width == 0 || entry - target < width ? 0 : limit;
}
