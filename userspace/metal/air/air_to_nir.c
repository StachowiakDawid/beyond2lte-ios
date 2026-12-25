/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * One AIR module -> one nir_shader. The mapping from AIR's named metadata to
 * NIR's variables, bindings and system values is the table in docs/air.md
 * section 3.1; this file is that table in code, and nothing here decides
 * anything the table does not state.
 */

#include "air_private.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util/hash_table.h"
#include "nir_constant_expressions.h"
#include "util/u_math.h"

bool
air_error(struct air_ctx *c, const char *fmt, ...)
{
   if (!c->error[0]) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(c->error, sizeof(c->error), fmt, ap);
      va_end(ap);
   }
   return false;
}

void
air_note(struct air_ctx *c, const char *fmt, ...)
{
   struct air_shader_info *info = c->info;
   va_list ap;
   va_start(ap, fmt);
   char *text = ralloc_vasprintf(c->mem_ctx, fmt, ap);
   va_end(ap);
   /* the same note twice says nothing twice: two resources in one group, or a
    * callee translated for two call sites, would each add one */
   for (unsigned i = 0; i < info->num_notes; i++)
      if (!strcmp(info->notes[i], text))
         return;
   info->notes = reralloc(c->mem_ctx, info->notes, const char *, info->num_notes + 1);
   info->notes[info->num_notes++] = text;
}

/* -- values ------------------------------------------------------------- */

struct air_val *
air_val_ssa(struct air_ctx *c, nir_def *def)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_SSA;
   v->def = def;
   return v;
}

struct air_val *
air_val_ptr(struct air_ctx *c, struct air_ptr ptr)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_PTR;
   v->ptr = ptr;
   return v;
}

static struct air_val *
air_val_ptr_select(struct air_ctx *c, nir_def *cond,
                   struct air_val *a, struct air_val *b)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_PTR_SELECT;
   v->def = cond;
   v->num_elems = 2;
   v->elems = rzalloc_array(c->mem_ctx, struct air_val *, 2);
   v->elems[0] = a;
   v->elems[1] = b;
   return v;
}

/* Is this value a pointer in any of the three senses? */
static bool
val_is_pointerish(const struct air_val *v)
{
   return v && (v->kind == AIR_VAL_PTR || v->kind == AIR_VAL_PTR_SELECT);
}

/* Two resolutions that are the same resolution.
 *
 * This is what lets a `phi` or a `select` between pointers be answered without
 * choosing anything at run time, and it is needed rather than merely tidy:
 * LLVM duplicates a `getelementptr` onto two paths and then phis the copies
 * back together, so 207 of the pointer phis in Resident Evil 4's library have
 * two operands that name ONE member of ONE argument buffer. A pointer whose
 * byte offset is not a constant is compared by the def itself -- the same def
 * is the same offset, and two different defs cannot be proved equal here.
 */
static bool
same_ptr(const struct air_ptr *a, const struct air_ptr *b)
{
   if (a->class != b->class || a->binding != b->binding || a->is_image != b->is_image)
      return false;
   if (a->offset == b->offset)
      return true;
   if (!a->offset || !b->offset)
      return false;
   if (!nir_src_is_const(nir_src_for_ssa(a->offset)) ||
       !nir_src_is_const(nir_src_for_ssa(b->offset)))
      return false;
   return nir_src_as_uint(nir_src_for_ssa(a->offset)) ==
          nir_src_as_uint(nir_src_for_ssa(b->offset));
}

static struct air_val *
air_val_agg(struct air_ctx *c, unsigned n)
{
   struct air_val *v = rzalloc(c->mem_ctx, struct air_val);
   v->kind = AIR_VAL_AGG;
   v->num_elems = n;
   v->elems = rzalloc_array(c->mem_ctx, struct air_val *, MAX2(n, 1));
   return v;
}

void
air_set(struct air_ctx *c, const struct air_value *v, struct air_val *val)
{
   _mesa_hash_table_insert(c->values, v, val);
}

unsigned
air_nir_bit_size(struct air_ctx *c, const struct air_type *t)
{
   unsigned bits = air_type_bit_size(air_type_scalar(t));
   /* NIR has no i1 in SSA: booleans are 1-bit defs, which it does have.
    *
    * It has no 2- or 4-bit integer at all, though, and that is not a
    * hypothetical: an HLSL bit field reaches AIR as `i2` or `i4` through
    * SPIRV-Cross, and every NIR builder handed one ASSERTS instead of
    * refusing -- "Invalid Boolean size", "Invalid bit size" and "Invalid nir
    * alu bit size" between them aborted 495 of Resident Evil 4's modules the
    * first time the argument-buffer interface let them get as far as their
    * bodies. An abort is not a refusal: it says nothing a report can count and
    * it takes the run with it. So the width is named here, once, and 32 is
    * returned so that the instruction under construction stays well formed
    * while the error just set discards the shader.
    */
   if (bits != 1 && bits != 8 && bits != 16 && bits != 32 && bits != 64) {
      /* Zero is a different fact wearing the same symptom, and saying so in one
       * message made 79 modules read as carrying a 0-bit integer when what they
       * carry is a clip-distance ARRAY as a shader output: air_type_bit_size has
       * no answer for an aggregate, and this used to return it unexamined, so
       * `[4 x float]` became a one-component float output and four clip planes
       * became one with nothing in any log. A width NIR cannot hold and a type
       * that has no single width are both refusals, and they are not the same
       * refusal.
       */
      if (!bits)
         air_error(c, "instruction: %s where a number belongs, which has no single "
                      "NIR width",
                   t->kind == AIR_TYPE_ARRAY ? "an array" :
                   t->kind == AIR_TYPE_STRUCT ? "a struct" :
                   t->kind == AIR_TYPE_POINTER ? "a pointer" : "a value of no size");
      else
         air_error(c, "instruction: a %u-bit integer, which is a width NIR does not have",
                   bits);
      return 32;
   }
   return bits;
}

unsigned
air_nir_components(const struct air_type *t)
{
   return t->kind == AIR_TYPE_VECTOR ? t->count : 1;
}

/* The glsl type a NIR function parameter needs to carry a value of this AIR
 * type, matching what air_nir_bit_size and air_nir_components say the def will
 * be. NIR tracks a value's real type by use, so the only thing that has to be
 * right here is the shape.
 */
static const struct glsl_type *
param_glsl_type(struct air_ctx *c, const struct air_type *t)
{
   unsigned bits = air_nir_bit_size(c, t);
   return glsl_vector_type(bits == 1 ? GLSL_TYPE_BOOL :
                           bits == 8 ? GLSL_TYPE_UINT8 :
                           bits == 16 ? GLSL_TYPE_FLOAT16 :
                           bits == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_UINT,
                           air_nir_components(t));
}

/* Whether a struct member is a number this frontend can hand through a
 * function parameter -- a scalar or a vector of one. Everything else takes no
 * parameter: an array, a nested struct, a pointer. In practice the one that
 * occurs is the tail padding Metal's compiler puts on a vertex-output struct
 * (`[8 x i8]`), which the shader never writes and the caller never reads.
 */
static bool
ret_member_is_number(const struct air_type *m)
{
   if (m->kind != AIR_TYPE_VECTOR && m->kind != AIR_TYPE_INT && !air_type_is_float(m))
      return false;
   const struct air_type *sc = air_type_scalar(m);
   return sc->kind == AIR_TYPE_INT || air_type_is_float(sc);
}

/* beyond2lte: the numbers a returned value is made of, depth first: one for a scalar or a vector, and for a struct
 * or an array those of its members. A pointer is none (returns_pointer_struct). */
static unsigned
ret_leaves(const struct air_type *t, const struct air_type **out, unsigned n)
{
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned members = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      for (unsigned i = 0; i < members; i++)
         n = ret_leaves(t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem, out, n);
      return n;
   }
   if (!ret_member_is_number(t))
      return n;
   if (out)
      out[n] = t;
   return n + 1;
}

/* beyond2lte: a pointer to a function. It is the one pointer with a value: the function's number in the module,
 * from 1, in 32 bits. A table of them is memory like any other (translate_indirect_call). */
static bool
is_function_pointer(const struct air_type *t)
{
   return t && t->kind == AIR_TYPE_POINTER && t->elem && t->elem->kind == AIR_TYPE_FUNCTION;
}

static bool
is_resolved_pointer(const struct air_type *t)
{
   return t->kind == AIR_TYPE_POINTER && !is_function_pointer(t);
}

static const struct air_type function_number_type = { .kind = AIR_TYPE_INT, .bits = 32 };

static uint32_t
function_number(const struct air_module *m, const struct air_value *v)
{
   for (unsigned i = 0; i < m->num_functions; i++)
      if (&m->functions[i]->base == v)
         return i + 1;
   return 0;
}

static struct air_val *air_constant_val(struct air_ctx *c, const struct air_constant *k);

struct air_val *
air_get(struct air_ctx *c, const struct air_value *v)
{
   struct hash_entry *e = _mesa_hash_table_search(c->values, v);
   if (e)
      return e->data;
   const struct air_constant *k = air_value_as_constant(v);
   if (k || v->kind == AIR_VALUE_FUNCTION) {
      /* A constant is built once and then reused from wherever it is asked
       * for, so it must be somewhere that dominates all of those places. A
       * constant has no operands, so the top of the entry block always will.
       *
       * Built at the cursor of its first use instead, a constant that LLVM
       * shares between a conditional block and a block after it is a use that
       * its def does not dominate -- and nothing complains, because
       * nir_lower_goto_ifs runs nir_repair_ssa, which repairs such a use into
       * a phi whose other edge is undef. That is how `phi i16 [ %30, %27 ],
       * [ -1, %22 ]` in MetalFaceMask_AddSeedPoint became `phi b3: %92,
       * b4: %0 (undefined)`: the -1 was the same constant as the one the
       * compare after the branch uses, so the store on the entry edge pointed
       * at a def inside the branch (docs/air.md section 5).
       */
      bool outer = !c->in_const;
      nir_cursor use = c->b.cursor;
      if (outer) {
         c->in_const = true;
         c->b.cursor = c->const_cursor;
      }
      struct air_val *val = k ? air_constant_val(c, k)
                              : air_val_ssa(c, nir_imm_int(&c->b, function_number(c->m, v)));
      if (outer) {
         c->const_cursor = c->b.cursor;
         c->b.cursor = use;
         c->in_const = false;
      }
      if (val)
         air_set(c, v, val);
      return val;
   }
   air_error(c, "instruction: a %s value used before it is defined%s%s",
             v->kind == AIR_VALUE_GLOBAL ? "global" :
             v->kind == AIR_VALUE_FUNCTION ? "function" :
             v->kind == AIR_VALUE_ARGUMENT ? "argument" :
             v->kind == AIR_VALUE_INSTRUCTION ? "computed" : "metadata",
             v->name ? " " : "", v->name ? v->name : "");
   return NULL;
}

nir_def *
air_get_ssa(struct air_ctx *c, const struct air_value *v)
{
   struct air_val *val = air_get(c, v);
   if (!val)
      return NULL;
   if (val->kind != AIR_VAL_SSA) {
      air_error(c, "instruction: %s where a number belongs",
                val->kind == AIR_VAL_PTR ? "a pointer" :
                val->kind == AIR_VAL_PTR_SELECT ? "a chosen pointer" : "an aggregate");
      return NULL;
   }
   return val->def;
}

/* -- constants ---------------------------------------------------------- */

static nir_def *
scalar_constant(struct air_ctx *c, const struct air_type *t, uint64_t bits)
{
   unsigned n = air_type_bit_size(t);
   if (t->kind == AIR_TYPE_INT && t->bits == 1)
      return nir_imm_bool(&c->b, bits & 1);
   if (air_type_is_float(t)) {
      switch (n) {
      case 16: return nir_imm_intN_t(&c->b, bits, 16);
      case 32: return nir_imm_int(&c->b, (uint32_t)bits);
      case 64: return nir_imm_int64(&c->b, bits);
      default: break;
      }
   }
   return nir_imm_intN_t(&c->b, bits, MAX2(n, 1));
}

/* The float bits of a constant have to come through unchanged: a float
 * constant is built as an integer of the same bits and reinterpreted, so
 * that no NaN payload or denormal is rewritten on the way.
 */
static nir_def *
reinterpret_float(struct air_ctx *c, const struct air_type *t, nir_def *bits)
{
   if (!air_type_is_float(t))
      return bits;
   return nir_mov(&c->b, bits); /* same bits, and NIR tracks the type by use */
}

static struct air_val *
air_constant_val(struct air_ctx *c, const struct air_constant *k)
{
   const struct air_type *t = k->base.type;

   if (is_function_pointer(t) && (k->ckind == AIR_CONST_NULL || k->ckind == AIR_CONST_UNDEF ||
                                  k->ckind == AIR_CONST_POISON))
      return air_val_ssa(c, nir_imm_int(&c->b, 0));

   switch (k->ckind) {
   case AIR_CONST_INT:
   case AIR_CONST_FLOAT:
      return air_val_ssa(c, reinterpret_float(c, t, scalar_constant(c, air_type_scalar(t), k->u)));

   case AIR_CONST_NULL:
      if (t->kind == AIR_TYPE_POINTER) {
         struct air_ptr p = { .class = AIR_PTR_NONE, .pointee = t->elem };
         return air_val_ptr(c, p);
      }
      if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
         unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : t->count;
         struct air_val *v = air_val_agg(c, n);
         for (unsigned i = 0; i < n; i++) {
            const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem;
            struct air_constant z = { .base = { .kind = AIR_VALUE_CONSTANT, .type = et },
                                      .ckind = AIR_CONST_NULL };
            if (!(v->elems[i] = air_constant_val(c, &z)))
               return NULL;
         }
         return v;
      }
      return air_val_ssa(c, nir_imm_zero(&c->b, air_nir_components(t), air_nir_bit_size(c, t)));

   case AIR_CONST_UNDEF:
   case AIR_CONST_POISON:
      if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
         unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : t->count;
         struct air_val *v = air_val_agg(c, n);
         /* fields stay NONE until insertvalue puts something there */
         return v;
      }
      if (t->kind == AIR_TYPE_POINTER) {
         struct air_ptr p = { .class = AIR_PTR_NONE, .pointee = t->elem };
         return air_val_ptr(c, p);
      }
      return air_val_ssa(c, nir_undef(&c->b, air_nir_components(t), air_nir_bit_size(c, t)));

   case AIR_CONST_AGGREGATE: {
      if (t->kind == AIR_TYPE_VECTOR) {
         nir_def *comps[NIR_MAX_VEC_COMPONENTS];
         if (k->num_elems > NIR_MAX_VEC_COMPONENTS)
            return air_error(c, "instruction: a vector constant of %u elements", k->num_elems), NULL;
         for (unsigned i = 0; i < k->num_elems; i++)
            if (!(comps[i] = air_get_ssa(c, k->elems[i])))
               return NULL;
         return air_val_ssa(c, nir_vec(&c->b, comps, k->num_elems));
      }
      struct air_val *v = air_val_agg(c, k->num_elems);
      for (unsigned i = 0; i < k->num_elems; i++)
         if (!(v->elems[i] = air_get(c, k->elems[i])))
            return NULL;
      return v;
   }

   case AIR_CONST_DATA: {
      const struct air_type *et = t->kind == AIR_TYPE_STRUCT ? NULL : t->elem;
      if (!et)
         return air_error(c, "instruction: a data constant of a struct type"), NULL;
      if (t->kind == AIR_TYPE_VECTOR) {
         nir_def *comps[NIR_MAX_VEC_COMPONENTS];
         if (k->num_elems > NIR_MAX_VEC_COMPONENTS)
            return air_error(c, "instruction: a vector constant of %u elements", k->num_elems), NULL;
         for (unsigned i = 0; i < k->num_elems; i++)
            comps[i] = reinterpret_float(c, et, scalar_constant(c, et, k->data[i]));
         return air_val_ssa(c, nir_vec(&c->b, comps, k->num_elems));
      }
      struct air_val *v = air_val_agg(c, k->num_elems);
      for (unsigned i = 0; i < k->num_elems; i++)
         v->elems[i] = air_val_ssa(c, reinterpret_float(c, et, scalar_constant(c, et, k->data[i])));
      return v;
   }

   case AIR_CONST_EXPR:
      /* with opaque pointers the only constant expression left in the corpus
       * is a pointer bitcast, which is the pointer itself
       */
      if (k->expr_op == AIR_OP_CAST && k->expr_sub == AIR_CAST_BITCAST &&
          k->base.type->kind == AIR_TYPE_POINTER)
         return air_get(c, k->operands[0]);
      /* ... and a constant getelementptr, which the GL-on-Metal vertex shaders
       * use to name the first element of a module array
       * (`getelementptr inbounds ([2 x <4 x float>], ptr @g, i64 0, i64 0)`).
       * It is the instruction form with every index a constant, so the whole
       * walk is done here in integers and the result is the base pointer with
       * a constant byte offset and a narrowed pointee.
       */
      if (k->expr_op == AIR_OP_GEP) {
         if (k->num_operands < 2 || !k->src_type)
            return air_error(c, "instruction: a constant getelementptr with no base "
                                "or no source type"), NULL;
         struct air_val *base = air_get(c, k->operands[0]);
         if (!base)
            return NULL;
         if (base->kind != AIR_VAL_PTR)
            return air_error(c, "instruction: a constant getelementptr on something "
                                "that is not a pointer"), NULL;
         struct air_ptr p = base->ptr;
         const struct air_type *t = k->src_type;
         uint64_t off = 0, idx = 0;
         if (!air_const_uint(k->operands[1], &idx))
            return air_error(c, "instruction: a constant getelementptr whose first "
                                "index is not a constant"), NULL;
         off += idx * air_type_alloc_size(c->m, t);
         for (unsigned i = 2; i < k->num_operands; i++) {
            if (!air_const_uint(k->operands[i], &idx))
               return air_error(c, "instruction: a constant getelementptr with an index "
                                   "that is not a constant"), NULL;
            if (t->kind == AIR_TYPE_STRUCT) {
               if (idx >= t->num_members)
                  return air_error(c, "instruction: a constant getelementptr to struct "
                                      "field %u of %u", (unsigned)idx,
                                   t->num_members), NULL;
               off += air_struct_member_offset(c->m, t, idx);
               t = t->members[idx];
            } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
               off += idx * (t->kind == AIR_TYPE_ARRAY
                                ? air_type_alloc_size(c->m, t->elem)
                                : MAX2(air_type_bit_size(t->elem) / 8, 1));
               t = t->elem;
            } else {
               return air_error(c, "instruction: a constant getelementptr into a "
                                   "scalar"), NULL;
            }
         }
         p.pointee = t;
         if (off)
            p = air_ptr_add(c, p, nir_imm_int(&c->b, off));
         return air_val_ptr(c, p);
      }
      return air_error(c, "instruction: constant expression %u", k->expr_op), NULL;
   }
   return air_error(c, "instruction: constant kind %u", k->ckind), NULL;
}

/* -- memory ------------------------------------------------------------- */

struct air_ptr
air_ptr_add(struct air_ctx *c, struct air_ptr ptr, nir_def *bytes)
{
   if (!bytes)
      return ptr;
   if (!ptr.offset) {
      ptr.offset = bytes;
      return ptr;
   }
   /* Two constant offsets become one constant, and that is a correctness fix
    * rather than a tidiness.
    *
    * A cached constant is built in the const region at the top of the entry
    * block (air_get), while a module-scope variable's byte offset is built
    * where materialise_globals runs, which is BELOW that region. A constant
    * `getelementptr` into a threadgroup array -- `load i32, ptr addrspace(3)
    * getelementptr([16 x i32], ptr @tbl, i64 0, i64 9)`, which is how
    * SPIRV-Cross reads a fixed slot of one -- is a constant whose value was
    * therefore `iadd %globaloffset, 36` sitting above the def of
    * %globaloffset: a use its def does not dominate, which nir_validate
    * rejects with "src->_parent & SRC_TAG_SEEN". 115 of Resident Evil 4's
    * modules are that shape, and every one of them ABORTED the translator the
    * first time the argument-buffer interface let their bodies be reached.
    *
    * Folding the pair removes the reference: a global's offset is always a
    * constant here, so the whole chain is one immediate built in the const
    * region with no operand at all. The latent ordering hazard it stands on is
    * written down in docs/air.md rather than left to be rediscovered.
    */
   if (nir_src_is_const(nir_src_for_ssa(ptr.offset)) &&
       nir_src_is_const(nir_src_for_ssa(bytes)) &&
       ptr.offset->bit_size == 32 && bytes->bit_size == 32 &&
       ptr.offset->num_components == 1 && bytes->num_components == 1) {
      uint32_t sum = (uint32_t)nir_src_as_uint(nir_src_for_ssa(ptr.offset)) +
                     (uint32_t)nir_src_as_uint(nir_src_for_ssa(bytes));
      ptr.offset = nir_imm_int(&c->b, sum);
      return ptr;
   }
   ptr.offset = nir_iadd(&c->b, ptr.offset, bytes);
   return ptr;
}

static nir_def *
ptr_offset(struct air_ctx *c, struct air_ptr ptr)
{
   return ptr.offset ? ptr.offset : nir_imm_int(&c->b, 0);
}

/* B2L (B1L-0257): the constant byte offset of a local, or false when it is not a local at a constant offset */
static bool
b2l_scratch_const_offset(struct air_ctx *c, const struct air_val *p, uint64_t *off)
{
   if (!p || p->kind != AIR_VAL_PTR || p->ptr.class != AIR_PTR_SCRATCH)
      return false;
   nir_def *o = ptr_offset(c, p->ptr);
   if (!o || !nir_src_is_const(nir_src_for_ssa(o)))
      return false;
   *off = nir_src_as_uint(nir_src_for_ssa(o));
   return true;
}

static bool val_holds_ptr(const struct air_val *v);

/* beyond2lte: a resolved pointer that may come from another function of the shader: its offset is a def of
 * that function, so a constant one is built again here. NULL for a computed one, which cannot be. */
static struct air_val *
ptr_for_this_impl(struct air_ctx *c, struct air_val *v)
{
   if (v->kind != AIR_VAL_PTR)
      return val_holds_ptr(v) || v->kind == AIR_VAL_PTR_SELECT ? NULL : v;
   if (!v->ptr.offset || nir_cf_node_get_function(&v->ptr.offset->parent_instr->block->cf_node) == c->b.impl)
      return v;
   if (!nir_src_is_const(nir_src_for_ssa(v->ptr.offset)))
      return NULL;
   struct air_ptr p = v->ptr;
   p.offset = nir_imm_intN_t(&c->b, nir_src_as_uint(nir_src_for_ssa(p.offset)), p.offset->bit_size);
   return air_val_ptr(c, p);
}

static struct b2l_ptr_slot *
b2l_find_ptr_slot(struct air_ctx *c, uint64_t off)
{
   for (unsigned i = 0; i < c->b2l_num_ptr_slots; i++)
      if (c->b2l_ptr_slots[i].offset == off)
         return &c->b2l_ptr_slots[i];
   return NULL;
}

nir_def *
air_load_ptr(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type, unsigned align)
{
   unsigned comps = air_nir_components(type);
   unsigned bits = air_nir_bit_size(c, type);
   if (type->kind == AIR_TYPE_POINTER)
      return air_error(c, "instruction: a pointer loaded from memory (argument buffers)"), NULL;
   if (!align)
      align = MAX2(bits / 8, 1);

   /* a 1-bit load is a byte in memory */
   bool as_bool = bits == 1;
   if (as_bool)
      bits = 8;

   nir_def *off = ptr_offset(c, ptr);
   nir_def *res;
   switch (ptr.class) {
   case AIR_PTR_UBO:
      res = nir_load_ubo(&c->b, comps, bits, nir_imm_int(&c->b, ptr.binding), off,
                         .align_mul = align, .align_offset = 0, .range_base = 0, .range = ~0);
      break;
   case AIR_PTR_SSBO:
      res = nir_load_ssbo(&c->b, comps, bits, nir_imm_int(&c->b, ptr.binding), off,
                          .align_mul = align, .align_offset = 0);
      break;
   case AIR_PTR_SHARED:
      res = nir_load_shared(&c->b, comps, bits, off, .base = 0, .align_mul = align);
      break;
   case AIR_PTR_SCRATCH:
      res = nir_load_scratch(&c->b, comps, bits, off, .align_mul = align);
      break;
   case AIR_PTR_CONSTANT_DATA:
      if (!c->global_plan[ptr.binding].table_size)
         return air_error(c, "instruction: a load from a constant table whose values are not plain numbers"), NULL;
      res = nir_load_constant(&c->b, comps, bits, off, .base = c->global_plan[ptr.binding].table_base,
                              .range = c->global_plan[ptr.binding].table_size, .align_mul = align);
      break;
   case AIR_PTR_FUNCTION_CONSTANT: {
      /* its value is known at pipeline creation, so the load is that value */
      const struct air_constant_value *v = NULL;
      for (unsigned i = 0; c->options && i < c->options->num_constants; i++)
         if (c->options->constants[i].index == ptr.binding)
            v = &c->options->constants[i];
      if (!v)
         return air_error(c, "interface: function constant %u has no value", ptr.binding), NULL;
      if (comps == 1) {
         res = nir_imm_intN_t(&c->b, v->bits, as_bool ? 8 : bits);
         break;
      }
      /* A VECTOR function constant. Metal allows one and the GL-on-Metal
       * fragment shaders use two: `uchar3` opcode triples for the texture
       * combiners (`fc_color_opcodes0/1`, declared `<3 x i8>`).
       *
       * air_constant_value carries one 64-bit word per constant, so the
       * components have to be fields of it, and the packing is this frontend's
       * own interface with the runtime rather than something read out of
       * Apple's: component i sits at bit i*width, which is the word a memcpy
       * of the value would produce on this little-endian target. NOTHING HERE
       * MEASURES THAT -- every harness in tools/air supplies zero for every
       * constant, so all components are zero whatever the packing, and the
       * first thing that would tell a wrong packing from a right one is a
       * pipeline that sets one of these two constants.
       */
      if (comps * bits > 64)
         return air_error(c, "interface: a function constant of %u components of %u bits, "
                             "which does not fit the one word air_constant_value carries",
                          comps, bits), NULL;
      nir_def *fields[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < comps; i++) {
         uint64_t mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
         fields[i] = nir_imm_intN_t(&c->b, (v->bits >> (i * bits)) & mask,
                                    as_bool ? 8 : bits);
      }
      res = nir_vec(&c->b, fields, comps);
      break;
   }
   case AIR_PTR_ARGBUF:
      /* argbuf_load answers a load through an argument buffer before it gets
       * here, so this is a load that resolution could not make: through a
       * pointer CHOSEN at run time between two sets, which load_through_choice
       * would read from both of. There is nothing to read either way -- the
       * bytes in an argument buffer are the runtime's 8-byte handles.
       */
      return air_error(c, "instruction: a load of bytes out of an argument buffer"), NULL;
   case AIR_PTR_NONE:   /* B2L (B1L-0084): a null pointer reads 0, on a path its constant rules out */
      res = nir_imm_zero(&c->b, comps, bits);
      break;
   default:
      return air_error(c, "instruction: a load through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler"), NULL;
   }
   return as_bool ? nir_ine_imm(&c->b, res, 0) : res;
}

bool
air_store_ptr(struct air_ctx *c, struct air_ptr ptr, nir_def *value, unsigned align)
{
   unsigned comps = value->num_components;
   if (value->bit_size == 1) {
      value = nir_b2iN(&c->b, value, 8);
   }
   if (!align)
      align = MAX2(value->bit_size / 8, 1);

   nir_def *off = ptr_offset(c, ptr);
   switch (ptr.class) {
   case AIR_PTR_SSBO:
      nir_store_ssbo(&c->b, value, nir_imm_int(&c->b, ptr.binding), off,
                     .write_mask = BITFIELD_MASK(comps), .align_mul = align);
      return true;
   case AIR_PTR_SHARED:
      nir_store_shared(&c->b, value, off, .base = 0, .write_mask = BITFIELD_MASK(comps),
                       .align_mul = align);
      return true;
   case AIR_PTR_SCRATCH:
      nir_store_scratch(&c->b, value, off, .align_mul = align,
                        .write_mask = BITFIELD_MASK(comps));
      return true;
   case AIR_PTR_UBO:
   case AIR_PTR_CONSTANT_DATA:
      return air_error(c, "instruction: a store into constant memory");
   case AIR_PTR_ARGBUF:
      /* Writing a descriptor from inside the shader. The handle it would write
       * is the runtime's, and this frontend has resolved the set's members to
       * bindings rather than to addresses, so there is nothing to write.
       */
      return air_error(c, "instruction: a store into an argument buffer");
   default:
      return air_error(c, "instruction: a store through a %s pointer",
                       ptr.class == AIR_PTR_NONE ? "null" : "texture or sampler");
   }
}

/* -- metadata helpers --------------------------------------------------- */

static const char *
md_str(const struct air_md *node, unsigned i)
{
   if (!node || i >= node->num_ops || !node->ops[i] || node->ops[i]->kind != AIR_MD_STRING)
      return NULL;
   return air_md_string(node->ops[i]);
}

static bool
md_int(const struct air_md *node, unsigned i, uint64_t *out)
{
   if (!node || i >= node->num_ops || !node->ops[i] || node->ops[i]->kind != AIR_MD_VALUE)
      return false;
   /* zero is written as a null constant, as everywhere else in the bitcode */
   return air_const_uint(node->ops[i]->value, out);
}

/* the index of the operand after the key, or -1 */
static int
md_key(const struct air_md *node, const char *key)
{
   for (unsigned i = 0; i < (node ? node->num_ops : 0); i++) {
      const char *s = md_str(node, i);
      if (s && !strcmp(s, key))
         return i;
   }
   return -1;
}

static bool
md_key_int(const struct air_md *node, const char *key, uint64_t *out)
{
   int i = md_key(node, key);
   return i >= 0 && md_int(node, i + 1, out);
}

/* the operand after the key, when it is a nested node: the shape Apple uses for
 * a key whose value is itself a list, as `air.function_constant` is
 * (`!{ptr @__metal_implicit_fc_pred_6, !"bool", !"vtx_attr_has_texcoords"}`)
 */
static const struct air_md *
md_key_node(const struct air_md *node, const char *key)
{
   int i = md_key(node, key);
   if (i < 0 || (unsigned)(i + 1) >= node->num_ops || !node->ops[i + 1] ||
       node->ops[i + 1]->kind != AIR_MD_NODE)
      return NULL;
   return node->ops[i + 1];
}

static const char *
md_key_str(const struct air_md *node, const char *key)
{
   int i = md_key(node, key);
   return i >= 0 ? md_str(node, i + 1) : NULL;
}

static const struct air_named_md *
named_md(const struct air_module *m, const char *name)
{
   for (unsigned i = 0; i < m->num_named_md; i++)
      if (!strcmp(m->named_md[i].name, name))
         return &m->named_md[i];
   return NULL;
}

/* -- stage -------------------------------------------------------------- */

struct stage_md {
   gl_shader_stage stage;
   const char *md_name;
};

static const struct stage_md stages[] = {
   { MESA_SHADER_VERTEX, "air.vertex" },
   { MESA_SHADER_FRAGMENT, "air.fragment" },
   { MESA_SHADER_COMPUTE, "air.kernel" },
   { MESA_SHADER_NONE, "air.visible" },
};

static int
module_stage(const struct air_module *m, const struct air_md **entry)
{
   for (unsigned i = 0; i < ARRAY_SIZE(stages); i++) {
      const struct air_named_md *n = named_md(m, stages[i].md_name);
      if (n && n->num_ops >= 1 && n->ops[0] && n->ops[0]->kind == AIR_MD_NODE) {
         if (entry)
            *entry = n->ops[0];
         return stages[i].stage;
      }
   }
   return -2; /* no entry point at all */
}

int
air_module_stage(void *mem_ctx, const void *bitcode, size_t size, const char **calls,
                 const char **error)
{
   void *ctx = ralloc_context(mem_ctx);
   struct air_module *m = air_module_read(ctx, bitcode, size, error);
   if (!m) {
      ralloc_free(ctx);
      return -1;
   }

   if (calls) {
      size_t len = 1;
      for (unsigned i = 0; i < m->num_functions; i++) {
         const char *n = m->functions[i]->base.name;
         if (m->functions[i]->is_declaration && n && !strncmp(n, "air.", 4))
            len += strlen(n) + 1;
      }
      char *buf = rzalloc_size(mem_ctx, len), *p = buf;
      for (unsigned i = 0; i < m->num_functions; i++) {
         const char *n = m->functions[i]->base.name;
         if (m->functions[i]->is_declaration && n && !strncmp(n, "air.", 4)) {
            memcpy(p, n, strlen(n) + 1);
            p += strlen(n) + 1;
         }
      }
      *calls = buf;
   }

   int stage = module_stage(m, NULL);
   ralloc_free(ctx);
   return stage;
}

unsigned
air_module_function_constants(void *mem_ctx, const void *bitcode, size_t size,
                              struct air_constant_value **out)
{
   void *ctx = ralloc_context(mem_ctx);
   const char *err;
   struct air_module *m = air_module_read(ctx, bitcode, size, &err);
   *out = NULL;
   if (!m) {
      ralloc_free(ctx);
      return 0;
   }
   const struct air_named_md *n = named_md(m, "air.function_constants");
   unsigned num = 0;
   if (n && n->num_ops) {
      *out = rzalloc_array(mem_ctx, struct air_constant_value, n->num_ops);
      for (unsigned i = 0; i < n->num_ops; i++) {
         const struct air_md *node = n->ops[i];
         for (unsigned k = 1; k < (node ? node->num_ops : 0); k++) {
            uint64_t idx;
            if (md_int(node, k, &idx)) {
               (*out)[num++].index = idx;
               break;
            }
         }
      }
   }
   ralloc_free(ctx);
   return num;
}

/* -- the interface ------------------------------------------------------ */

/* AIR's names for what NIR calls system values */
enum air_sysval {
   AIR_SV_VERTEX_ID, AIR_SV_INSTANCE_ID, AIR_SV_BASE_VERTEX, AIR_SV_BASE_INSTANCE,
   AIR_SV_FRONT_FACING, AIR_SV_SAMPLE_ID, AIR_SV_SAMPLE_MASK_IN, AIR_SV_POINT_COORD,
   AIR_SV_THREAD_POS_GRID, AIR_SV_THREAD_POS_TG, AIR_SV_TG_POS_GRID,
   AIR_SV_THREADS_PER_TG, AIR_SV_TGS_PER_GRID, AIR_SV_THREAD_INDEX_TG,
   AIR_SV_THREADS_PER_GRID, AIR_SV_SIMD_LANE, AIR_SV_SIMD_INDEX, AIR_SV_SIMD_WIDTH,
   AIR_SV_SIMDS_PER_TG,
   AIR_SV_LAYER, AIR_SV_ZERO, AIR_SV_ONE,   /* beyond2lte */
};

static const struct { const char *key; enum air_sysval sv; } sysvals[] = {
   { "air.vertex_id", AIR_SV_VERTEX_ID },
   { "air.instance_id", AIR_SV_INSTANCE_ID },
   { "air.base_vertex", AIR_SV_BASE_VERTEX },
   { "air.base_instance", AIR_SV_BASE_INSTANCE },
   { "air.front_facing", AIR_SV_FRONT_FACING },
   { "air.sample_id", AIR_SV_SAMPLE_ID },
   { "air.sample_mask_in", AIR_SV_SAMPLE_MASK_IN },
   { "air.point_coord", AIR_SV_POINT_COORD },
   { "air.thread_position_in_grid", AIR_SV_THREAD_POS_GRID },
   { "air.thread_position_in_threadgroup", AIR_SV_THREAD_POS_TG },
   { "air.threadgroup_position_in_grid", AIR_SV_TG_POS_GRID },
   { "air.threads_per_threadgroup", AIR_SV_THREADS_PER_TG },
   { "air.threadgroups_per_grid", AIR_SV_TGS_PER_GRID },
   { "air.thread_index_in_threadgroup", AIR_SV_THREAD_INDEX_TG },
   { "air.threads_per_grid", AIR_SV_THREADS_PER_GRID },
   { "air.thread_index_in_simdgroup", AIR_SV_SIMD_LANE },
   { "air.simdgroup_index_in_threadgroup", AIR_SV_SIMD_INDEX },
   { "air.threads_per_simdgroup", AIR_SV_SIMD_WIDTH },
   { "air.simdgroups_per_threadgroup", AIR_SV_SIMDS_PER_TG },
   /* beyond2lte: the layer a fragment is drawn into; and what this driver only has one of -- a draw with
    * several viewports or an amplification above one is said by the runtime. VFX's shaders have all of
    * these behind function constants. */
   { "air.render_target_array_index", AIR_SV_LAYER },
   { "air.viewport_array_index", AIR_SV_ZERO },
   { "air.amplification_id", AIR_SV_ZERO },
   { "air.amplification_count", AIR_SV_ONE },
};

static nir_def *
load_sysval(struct air_ctx *c, enum air_sysval sv)
{
   switch (sv) {
   case AIR_SV_VERTEX_ID: return nir_load_vertex_id(&c->b);
   /* Metal's instance id counts from the base instance, GL's does not */
   case AIR_SV_INSTANCE_ID:
      return nir_iadd(&c->b, nir_load_instance_id(&c->b), nir_load_base_instance(&c->b));
   case AIR_SV_BASE_VERTEX: return nir_load_first_vertex(&c->b);
   case AIR_SV_BASE_INSTANCE: return nir_load_base_instance(&c->b);
   case AIR_SV_FRONT_FACING: return nir_load_front_face(&c->b, 1);
   case AIR_SV_SAMPLE_ID: return nir_load_sample_id(&c->b);
   case AIR_SV_SAMPLE_MASK_IN: return nir_load_sample_mask_in(&c->b);
   case AIR_SV_POINT_COORD: return nir_load_point_coord(&c->b);
   case AIR_SV_THREAD_POS_GRID: return nir_load_global_invocation_id(&c->b, 32);
   case AIR_SV_THREAD_POS_TG: return nir_load_local_invocation_id(&c->b);
   case AIR_SV_TG_POS_GRID: return nir_load_workgroup_id(&c->b);
   case AIR_SV_THREADS_PER_TG: return nir_load_workgroup_size(&c->b);
   case AIR_SV_TGS_PER_GRID: return nir_load_num_workgroups(&c->b);
   case AIR_SV_THREAD_INDEX_TG: return nir_load_local_invocation_index(&c->b);
   case AIR_SV_THREADS_PER_GRID:
      return nir_load_global_size(&c->b, 32);   /* B2L: compute_state_for knows about partial groups */
   case AIR_SV_SIMD_LANE: return nir_load_subgroup_invocation(&c->b);
   case AIR_SV_SIMD_INDEX: return nir_load_subgroup_id(&c->b);
   case AIR_SV_SIMD_WIDTH: return nir_load_subgroup_size(&c->b);
   /* ir3 has this one and computes it rather than reading a register:
    * ir3_nir_lower_subgroup_id_cs turns load_num_subgroups into
    * 1 + ((threads_per_threadgroup - 1) >> the SIMD-width shift), which folds
    * to a constant whenever the workgroup size is one (ir3_nir.c).
    */
   case AIR_SV_SIMDS_PER_TG: return nir_load_num_subgroups(&c->b);
   case AIR_SV_LAYER:
      return c->nir->info.stage == MESA_SHADER_FRAGMENT ? nir_load_layer_id(&c->b) : NULL;
   case AIR_SV_ZERO: return nir_imm_int(&c->b, 0);
   case AIR_SV_ONE: return nir_imm_int(&c->b, 1);
   }
   return NULL;
}

/* a system value cut or widened to the type the shader declared */
static nir_def *
fit(struct air_ctx *c, nir_def *def, const struct air_type *t)
{
   unsigned want = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   if (def->num_components > want)
      def = nir_trim_vector(&c->b, def, want);
   else if (def->num_components < want)
      def = nir_pad_vector(&c->b, def, want);
   if (def->bit_size != bits)
      def = air_type_is_float(air_type_scalar(t))
               ? nir_u2fN(&c->b, def, bits)
               : nir_u2uN(&c->b, def, bits);
   return def;
}

/* Returns the resource it added, so that a caller with more to say about it --
 * an argument-buffer member, which carries the Metal (set, id) it came from --
 * can fill the rest in; NULL when the node was refused.
 */
static struct air_resource *
add_resource(struct air_ctx *c, enum air_resource_kind kind, unsigned index, unsigned size,
             bool read, bool write, unsigned param, const struct air_md *node)
{
   struct air_shader_info *info = c->info;
   info->resources = reralloc(c->mem_ctx, info->resources, struct air_resource,
                              info->num_resources + 1);
   /* Metal's `[[raster_order_group(n)]]`. Until this was read it was DROPPED IN
    * SILENCE, and that is worth naming rather than just fixing: the branches of
    * translate_input match on the resource's kind and return, so the loop that
    * refuses an `air.*` key nobody handled never runs over a node whose kind is
    * recognised. Every key in such a node is therefore invisible unless
    * something looks for it by name -- which is how a shader could ask for
    * ordering between overlapping fragments and get none, with nothing in any
    * log saying so. `inplace_copy_{lpf,lph}` of QuartzCore's library ask for it
    * on the texture they write.
    */
   const char *name = md_key_str(node, "air.arg_name");
   uint64_t group = 0;
   bool has_group = md_key_int(node, "air.raster_order_group", &group);
   if (has_group) {
      if (group >= 32) {
         /* the bitmask has 32 bits; a group number past them would be recorded
          * as a different group, which is worse than not being recorded */
         air_error(c, "interface: raster order group %u", (unsigned)group);
         return NULL;
      }
      info->raster_order_groups |= 1u << group;
      /* What the hardware can do is not what was asked. The ask is per
       * resource; a6xx's GRAS_SC_CNTL.SINGLE_PRIM_MODE is per draw, and
       * freedreno drives it from pipe_blend_state.blend_coherent
       * (fd6_emit.cc, build_prim_mode). Setting that bit orders the whole draw,
       * which is MORE than the shader asked for -- safe, and slower. There is
       * no way to give exactly the ask and no way to give less, so the shader
       * is translated and the difference is said out loud here instead of being
       * left to a document.
       */
      air_note(c, "raster order group %u on %s %u (%s): a6xx orders a whole draw or "
                  "nothing (GRAS_SC_CNTL.SINGLE_PRIM_MODE), never one resource, so the "
                  "runtime must set pipe_blend_state.blend_coherent and the ordering "
                  "given is coarser than the shader asked for",
               (unsigned)group,
               kind == AIR_RESOURCE_IMAGE ? "image" :
               kind == AIR_RESOURCE_TEXTURE ? "texture" :
               kind == AIR_RESOURCE_SAMPLER ? "sampler" : "buffer",
               index, name ? name : "unnamed");
   }

   info->resources[info->num_resources] = (struct air_resource) {
      .kind = kind, .index = index, .size = size, .read = read, .write = write,
      .param = param,
      .name = name,
      .type_name = md_key_str(node, "air.arg_type_name"),
      .raster_order_group = has_group ? (int)group : -1,
      /* a direct argument: Metal names it by .index and there is no set */
      .argbuf_set = ~0u, .argbuf_id = ~0u,
   };
   return &info->resources[info->num_resources++];
}

static nir_variable *
make_io_var(struct air_ctx *c, nir_variable_mode mode, const struct air_type *t,
            unsigned location, const char *name)
{
   const struct glsl_type *gt;
   unsigned comps = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   if (air_type_is_float(air_type_scalar(t)))
      gt = bits == 16 ? glsl_f16vec_type(comps) : glsl_vec_type(comps);
   else
      gt = glsl_vector_type(bits == 16 ? GLSL_TYPE_INT16 : GLSL_TYPE_INT, comps);

   nir_variable *var = nir_variable_create(c->nir, mode, gt, name ? name : "io");
   var->data.location = location;
   return var;
}

/* fragment inputs and vertex outputs take the slots in the order they appear;
 * the runtime links the two sides by name (docs/air.md section 7.5;
 * link_varyings in air_metal.c)
 */
static const char *
varying_link_name(const struct air_md *node, const char *key)
{
   /* beyond2lte: the string behind the key, "user(NAME)" or "generated(...)", is the same on both sides */
   int at = md_key(node, key);
   const char *s = at >= 0 ? md_str(node, at + 1) : NULL;
   return s && strncmp(s, "air.", 4) ? s : md_key_str(node, "air.arg_name");
}

static void
add_varying(struct air_ctx *c, const char *name, unsigned slot, unsigned comps,
            const struct air_md *node)
{
   struct air_shader_info *info = c->info;
   info->varyings = reralloc(c->mem_ctx, info->varyings, struct air_varying,
                             info->num_varyings + 1);
   info->varyings[info->num_varyings++] = (struct air_varying) {
      .name = name, .slot = slot, .components = comps,
      .flat = md_key(node, "air.flat") >= 0,
      .centroid = md_key(node, "air.centroid") >= 0,
      .sample = md_key(node, "air.sample") >= 0,
      .no_perspective = md_key(node, "air.no_perspective") >= 0,
   };
}

/* Metal's `[[stage_in]]` / `[[attribute(n)]]`: a vertex attribute, read out of
 * a vertex buffer by the fetch hardware rather than computed by the shader.
 *
 * AIR HAS NO STAGE-IN STRUCT. Apple's compiler flattens it: each member is an
 * ordinary parameter of the entry point carrying its own node, and the struct
 * type does not appear in the module at all. QuartzCore's std_vert0_lpf is the
 * shape, read out of the real library and not inferred:
 *
 *   define <{ <4 x float>, <4 x float>, <2 x float> }> @std_vert0_lpf(
 *       <4 x float> %0, <2 x float> %1, <4 x float> %2, ptr addrspace(2) %3, ...)
 *   !19 = !{!20, !21, !22, !23, !24}
 *   !20 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1,
 *           !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
 *   !21 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1,
 *           !"air.arg_type_name", !"float2", !"air.arg_name", !"texcoord0",
 *           !"air.arg_unused"}
 *   !22 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 3, i32 1,
 *           !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
 *
 * Three things in that are worth saying out loud, because each one would be
 * guessed wrong:
 *
 *   - the index is Metal's `[[attribute(n)]]` and NOT a position in the list.
 *     These three are 0, 1 and 3, so a translator that numbered them in order
 *     would feed `color` from attribute 2 -- a wrong vertex, drawn, with
 *     nothing to say so.
 *   - `air.arg_unused` occurs ON an attribute, and eight of QuartzCore's
 *     fourteen such shaders have one. Nothing reads it, so no NIR input is made:
 *     an input costs a VFD fetch slot and makes the pipeline demand a binding
 *     that the application's MTLVertexDescriptor may legally not have for an
 *     attribute the shader does not read.
 *   - the format, offset, stride and buffer of the attribute are NOWHERE in
 *     the module. They are the MTLVertexDescriptor's, which is API state. What
 *     this builds is the shader's half of the match, recorded in
 *     air_shader_info.vertex_attributes for the runtime to check against it.
 *
 * The NIR input is always 32 bits wide and the value narrowed afterwards, which
 * is a decision with a measurement behind it rather than a convention copied
 * from GL: ir3 is perfectly willing to put a 16-bit vertex input in the half
 * register file -- a `half4` attribute compiles to `@in(hr0.x)` and a
 * `cov.f16f32` -- but `ir3_shader_variant.inputs[]` has no half flag (only
 * `outputs[]` does), prints that input as `r0.x`, and
 * `fd6_program.cc:emit_vfd_dest` programs VFD_DEST_CNTL_INSTR_REGID straight
 * out of that field. The fetch would write the full register while the shader
 * read the half one. 32 bits in and a narrowing instruction keeps this in the
 * regime both freedreno drivers use, and the VFD converts the format either way.
 */
static void
add_vertex_attribute(struct air_ctx *c, const struct air_md *node, unsigned index,
                     unsigned comps, unsigned bits, bool is_float, bool used,
                     unsigned driver_location)
{
   struct air_shader_info *info = c->info;
   const char *tn = md_key_str(node, "air.arg_type_name");

   /* `int4` and `uint4` are the same `<4 x i32>`, so the sign is in Apple's
    * reflection string and in nothing the translator can see. `packed_uchar4`
    * is the same question with a prefix.
    */
   const char *base = tn;
   if (base && !strncmp(base, "packed_", 7))
      base += 7;
   enum air_attribute_base_type bt =
      is_float ? AIR_ATTRIB_FLOAT :
      (base && base[0] == 'u') ? AIR_ATTRIB_UINT : AIR_ATTRIB_INT;

   const struct air_md *fc = md_key_node(node, "air.function_constant");

   info->vertex_attributes = reralloc(c->mem_ctx, info->vertex_attributes,
                                      struct air_vertex_attribute,
                                      info->num_vertex_attributes + 1);
   info->vertex_attributes[info->num_vertex_attributes++] =
      (struct air_vertex_attribute) {
         .index = index,
         .location = VERT_ATTRIB_GENERIC0 + index,
         .driver_location = driver_location,
         .components = comps,
         .bit_size = bits,
         .base_type = bt,
         .name = md_key_str(node, "air.arg_name"),
         .type_name = tn,
         .used = used,
         /* operand 2 of the predicate node is its name; 0 is the global and 1
          * its type (`!"bool"`) */
         .function_constant = md_str(fc, 2),
      };
   if (used)
      info->vertex_attributes_read |= 1u << index;
}

static bool
translate_vertex_attribute(struct air_ctx *c, const struct air_md *node, unsigned param,
                           const struct air_type *t)
{
   const char *tn = md_key_str(node, "air.arg_type_name");
   const char *name = md_key_str(node, "air.arg_name");

   int li = md_key(node, "air.location_index");
   uint64_t index = 0, span = 1;
   if (li < 0 || !md_int(node, li + 1, &index))
      return air_error(c, "interface: a vertex input (%s) with no air.location_index",
                       name ? name : "unnamed");

   /* The second integer after the key. What it MEANS is inferred -- Apple's own
    * form for an array of resources, where it is the number of consecutive
    * indices the argument takes -- and nothing in reach can exercise another
    * value: all 974 air.location_index nodes of the five system libraries and
    * all 4 764 on Resident Evil 4's vertex inputs carry 1. An attribute
    * spanning several indices (a matrix member of a stage-in struct is the case
    * that would) is therefore refused by name rather than silently read from
    * the first of them.
    */
   if (md_int(node, li + 2, &span) && span != 1)
      return air_error(c, "interface: a vertex input (%s) spanning %u attribute indices",
                       name ? name : "unnamed", (unsigned)span);

   /* Metal has 31 attribute slots; NIR's gl_vert_attrib has 16 generic ones,
    * and VERT_ATTRIB_GENERIC0 + 16 is VERT_ATTRIB_EDGEFLAG. Unchecked, index
    * 16 translated onto the edge flag and index 30 past the end of the enum --
    * both compiled through ir3 without a word, which is the failure this
    * refusal exists to replace.
    */
   if (index >= MAX_VERTEX_GENERIC_ATTRIBS)
      return air_error(c, "interface: vertex attribute %u (%s), and NIR has %u generic "
                          "vertex attributes",
                       (unsigned)index, name ? name : "unnamed",
                       MAX_VERTEX_GENERIC_ATTRIBS);

   /* Two members at one index would make two NIR inputs at one location, two
    * VFD fetches into the same register, and a pipeline whose element array is
    * longer than the attribute set it describes. Metal forbids it; refusing is
    * what keeps a malformed module from being drawn.
    */
   for (unsigned i = 0; i < c->info->num_vertex_attributes; i++)
      if (c->info->vertex_attributes[i].index == index)
         return air_error(c, "interface: two vertex inputs at attribute %u (%s and %s)",
                          (unsigned)index,
                          c->info->vertex_attributes[i].name
                             ? c->info->vertex_attributes[i].name : "unnamed",
                          name ? name : "unnamed");

   if (!ret_member_is_number(t))
      return air_error(c, "interface: a vertex input (%s) of type %s, which is neither a "
                          "scalar nor a vector",
                       name ? name : "unnamed", tn ? tn : "?");

   unsigned comps = air_nir_components(t);
   unsigned bits = air_nir_bit_size(c, t);
   bool is_float = air_type_is_float(air_type_scalar(t));
   /* A vertex attribute is one fetch of at most four components; `double` has
    * no place in MSL at all, and an `i1` or an `i64` attribute has no
    * MTLVertexFormat to come from.
    */
   if (comps > 4 || (is_float ? (bits != 16 && bits != 32)
                              : (bits != 8 && bits != 16 && bits != 32)))
      return air_error(c, "interface: a vertex input (%s) of type %s",
                       name ? name : "unnamed", tn ? tn : "?");

   if (md_key(node, "air.arg_unused") >= 0) {
      add_vertex_attribute(c, node, index, comps, bits, is_float, false, ~0u);
      c->params[param] = air_val_ssa(c, nir_undef(&c->b, comps, bits));
      return true;
   }

   unsigned location = VERT_ATTRIB_GENERIC0 + index;
   const struct glsl_type *gt = is_float ? glsl_vec_type(comps)
                                         : glsl_vector_type(GLSL_TYPE_INT, comps);
   nir_variable *var = nir_variable_create(c->nir, nir_var_shader_in, gt,
                                           name ? name : "attr");
   var->data.location = location;
   unsigned driver_location = c->nir->num_inputs++;
   var->data.driver_location = driver_location;
   /* An interpolation mode is a fragment-stage word and INTERP_MODE_SMOOTH on a
    * vertex attribute would be a claim about something that does not happen.
    */
   var->data.interpolation = INTERP_MODE_NONE;

   /* nir_shader_gather_info does not run on this path (ir3 calls it only for a
    * binning variant), so what it would have set is set here, as for the
    * fragment position above. A runtime matching an MTLVertexDescriptor can
    * read either this or air_shader_info.vertex_attributes_read.
    */
   c->nir->info.inputs_read |= BITFIELD64_BIT(location);

   nir_def *v = nir_load_var(&c->b, var);
   if (bits != 32) {
      /* The fetch delivered a full register; the shader asked for a narrower
       * type. For an integer this is a truncation and the same instruction for
       * either sign -- which of the two the HARDWARE must do when it widens an
       * 8- or 16-bit component to 32 bits is the format's business, and the
       * format is the MTLVertexDescriptor's.
       */
      v = is_float ? nir_f2f16(&c->b, v) : nir_u2uN(&c->b, v, bits);
   }
   add_vertex_attribute(c, node, index, comps, bits, is_float, true, driver_location);

   /* An attribute the module reads only when a function-constant predicate is
    * true is still a fetch here, and that is a caveat rather than an error: the
    * parameter exists whatever the predicate says, so the input is built and
    * vertex_attributes_read gets its bit. A runtime that required a binding for
    * every bit of that mask would refuse a perfectly legal pipeline -- one
    * whose function constants say the attribute is absent and whose
    * MTLVertexDescriptor therefore configures nothing at that index. Which it
    * is cannot be decided here, because the value of the predicate is the
    * pipeline's: these globals are written by the module's air.static_init
    * constructor from the constants the API supplies. So the condition goes in
    * the log at translation time rather than only in a document.
    */
   const struct air_md *fc = md_key_node(node, "air.function_constant");
   if (fc) {
      const char *pred = md_str(fc, 2);
      air_note(c, "vertex attribute %u (%s) is gated by the function-constant predicate "
                  "%s: the parameter exists either way, so the attribute is fetched and "
                  "its bit is in vertex_attributes_read, and a pipeline whose constants "
                  "make the predicate false may legally configure nothing at that index "
                  "-- the runtime must read air_vertex_attribute.function_constant before "
                  "demanding a binding",
               (unsigned)index, name ? name : "unnamed", pred ? pred : "(unnamed)");
   }

   c->params[param] = air_val_ssa(c, v);
   return true;
}

/* -- argument buffers ---------------------------------------------------- */

/* The module's own declaration of a named struct type, by that name.
 *
 * This is the SECOND statement of what an argument buffer holds. Apple's
 * metadata is the first; it names every member's kind, index and access but
 * not its address space -- not one of the 82 048 members of Resident Evil 4's
 * 7 857 argument buffers carries `air.address_space` -- and a constant buffer
 * bound as a device buffer is a shader reading the wrong descriptor with
 * nothing to say so. The struct type says it, member by member, and the two
 * descriptions are checked against each other before anything is bound: the
 * member count, every member's byte offset and every member's size. They
 * agree on all 7 857 sets of that library, which is what makes using it a
 * reading rather than a guess.
 */
/* beyond2lte: "struct.NAME", or LLVM's "struct.NAME.547" for a name that several of the modules Apple linked
 * together had. */
static bool
struct_is_called(const struct air_type *t, const char *name)
{
   size_t n = strlen(name);
   if (t->kind != AIR_TYPE_STRUCT || t->opaque || !t->name || strncmp(t->name, name, n))
      return false;
   const char *s = t->name + n;
   if (!*s)
      return true;
   if (*s != '.' || !s[1])
      return false;
   for (s++; *s; s++)
      if (*s < '0' || *s > '9')
         return false;
   return true;
}

/* The member of a struct type at this byte with this size, or -1 */
static int
struct_field_at(const struct air_module *m, const struct air_type *st, uint64_t off, uint64_t size)
{
   for (unsigned i = 0; i < st->num_members; i++)
      if (air_struct_member_offset(m, st, i) == off && air_type_alloc_size(m, st->members[i]) == size)
         return (int)i;
   return -1;
}

/* One member of an argument buffer's air.struct_type_info. A value whose own type is a struct has that
 * struct's node first, and its id where another member has a descriptor. */
struct argbuf_field {
   uint64_t off, size;          /* size: of the whole member, an array's elements together */
   uint64_t count;
   const char *type, *name;
   const struct air_md *desc;   /* NULL for a member of a struct type ... */
   const struct air_md *inner;  /* ... whose own members these are ... */
   uint64_t id;                 /* ... with ids counted from this one */
};

static bool
argbuf_field(const struct air_md *sti, unsigned *at, struct argbuf_field *f, const char **why)
{
   unsigned i = *at;
   uint64_t count = 0;
   const char *lead = md_str(sti, i);
   bool is_struct = lead && !strcmp(lead, "air.struct_type_info");

   *f = (struct argbuf_field) { 0 };
   if (is_struct) {
      f->inner = i + 1 < sti->num_ops && sti->ops[i + 1] && sti->ops[i + 1]->kind == AIR_MD_NODE
                    ? sti->ops[i + 1] : NULL;
      i += 2;
   }
   f->type = md_str(sti, i + 3);
   f->name = md_str(sti, i + 4);
   if (!md_int(sti, i, &f->off) || !md_int(sti, i + 1, &f->size) || !md_int(sti, i + 2, &count) ||
       !f->type || !f->name) {
      *why = lead ? lead : "something this translator cannot read";
      return false;
   }
   f->count = MAX2(count, 1);
   f->size *= f->count;
   const char *key = md_str(sti, i + 5);
   if (!key || strcmp(key, "air.indirect_argument") || i + 6 >= sti->num_ops || !sti->ops[i + 6]) {
      *why = key ? key : "nothing";
      return false;
   }
   if (sti->ops[i + 6]->kind == AIR_MD_NODE)
      f->desc = sti->ops[i + 6];
   else if (!is_struct || !md_int(sti, i + 6, &f->id)) {
      *why = "a descriptor this translator cannot read";
      return false;
   }
   *at = i + 7;
   return true;
}

static const struct air_type *
named_struct(const struct air_module *m, const char *name, const struct air_md *sti)
{
   const struct air_type *first = NULL;
   for (unsigned i = 0; i < m->num_types; i++) {
      const struct air_type *t = &m->types[i];
      if (!struct_is_called(t, name))
         continue;
      if (!first)
         first = t;
      /* of several with the name, the one laid out as the metadata says */
      bool fits = true;
      for (unsigned at = 0; fits && at < sti->num_ops;) {
         struct argbuf_field f;
         const char *why;
         fits = argbuf_field(sti, &at, &f, &why) && struct_field_at(m, t, f.off, f.size) >= 0;
      }
      if (fits)
         return t;
   }
   return first;   /* argbuf_members says what does not fit */
}

/* The `air.*` key of a descriptor this frontend does not bind, for the refusal
 * to name -- `air.command_buffer` and `air.render_pipeline_state` are the two
 * in reach, both in the one kernel of Resident Evil 4 that encodes draws on
 * the GPU. The housekeeping keys every descriptor carries are skipped so that
 * the message names the kind and not the first word in the node.
 */
static const char *
descriptor_kind_key(const struct air_md *desc)
{
   static const char *const plumbing[] = {
      "air.location_index", "air.arg_name", "air.arg_type_name", "air.arg_type_size",
      "air.arg_type_align_size", "air.struct_type_info", "air.address_space",
      "air.buffer_size", "air.read", "air.write", "air.read_write", "air.sample",
      "air.arg_unused", "air.raster_order_group", "air.indirect_argument",
   };
   for (unsigned i = 0; i < (desc ? desc->num_ops : 0); i++) {
      const char *s = md_str(desc, i);
      if (!s || strncmp(s, "air.", 4))
         continue;
      bool known = false;
      for (unsigned k = 0; k < ARRAY_SIZE(plumbing); k++)
         known |= !strcmp(s, plumbing[k]);
      if (!known)
         return s;
   }
   return NULL;
}

/* `air.struct_type_info` of an argument buffer, into a member table.
 *
 * The shape, read off Apple's own output: five fixed fields -- byte offset,
 * size, a flag, the type name, the member name -- and then the key
 * `air.indirect_argument` and a node, which is an ORDINARY resource
 * descriptor. It differs from a direct `air.buffer` / `air.texture` /
 * `air.sampler` argument in one operand, the leading integer, which is the
 * member's number in the set where a direct argument's is its parameter
 * number. So everything needed to bind it is in the vocabulary
 * translate_input has read since the beginning.
 *
 * A member whose key comes BEFORE the five fields is how Apple writes one
 * whose own type is a struct (`!"air.struct_type_info", !N, i32 off, ...`),
 * which in an argument buffer is inline constant data rather than a resource;
 * that falls into the first refusal below, as it must -- the runtime's half of
 * this feature records descriptors against (buffer, offset) and has no bytes
 * to record for a member that is not one.
 */
static bool
argbuf_members(struct air_ctx *c, const struct air_md *sti, const struct air_type *st,
               struct air_argbuf *ab, uint64_t base, uint64_t base_id)
{
   /* st is NULL for a type the module does not declare: LLVM drops one that only offsets were left of. The
    * members then have to give their own address space, which these modules' do. */
   unsigned n = ab->num_members;
   bool *named = rzalloc_array(c->mem_ctx, bool, MAX2(st ? st->num_members : 0, 1));
   for (unsigned i = 0; i < sti->num_ops; n = ab->num_members) {
      struct argbuf_field f;
      const char *odd = NULL;
      if (!argbuf_field(sti, &i, &f, &odd))
         return air_error(c, "interface: member %u of the argument buffer %s is "
                             "described by %s and not by five fields and a descriptor",
                          n, ab->name ? ab->name : "unnamed", odd);
      uint64_t off = f.off, msize = f.size;
      const char *mtype = f.type, *mname = f.name;
      const struct air_md *desc = f.desc;

      /* against the module's own struct type */
      int field = st ? struct_field_at(c->m, st, off, msize) : -1;
      if (st && field < 0)
         return air_error(c, "interface: member %s of the argument buffer %s is %u bytes "
                             "at byte %u, and the module's struct type has no such member "
                             "there", mname, ab->name ? ab->name : "unnamed",
                          (unsigned)msize, (unsigned)off);
      const struct air_type *mt = st ? st->members[field] : NULL;
      if (st)
         named[field] = true;

      /* A struct inside the set: its members, with their places and ids counted from its own. An array of
       * structs of plain values stays one value; of anything else, it is a choice of descriptors. */
      if (!desc && f.inner && f.count == 1) {
         if (mt && mt->kind != AIR_TYPE_STRUCT)
            return air_error(c, "interface: member %s of the argument buffer %s is a struct in "
                                "the metadata and none in the module's type", mname,
                             ab->name ? ab->name : "unnamed");
         if (!argbuf_members(c, f.inner, mt, ab, base + off, base_id + f.id))
            return false;
         continue;
      }
      for (unsigned at = 0; !desc && f.inner && at < f.inner->num_ops;) {
         struct argbuf_field in;
         if (!argbuf_field(f.inner, &at, &in, &odd) ||
             (in.desc ? md_key(in.desc, "air.indirect_constant") < 0 : in.inner != NULL))
            return air_error(c, "interface: member %s of the argument buffer %s is an array of "
                                "structs with descriptors in them", mname,
                             ab->name ? ab->name : "unnamed");
      }
      off += base;

      /* A plain value: its bytes are in the set, where -constantDataAtIndex: let the application write
       * them, and a load of it reads the set as a constant buffer (argbuf_value_ptr). */
      if (!desc || md_key(desc, "air.indirect_constant") >= 0) {
         int at = desc ? md_key(desc, "air.location_index") : -1;
         uint64_t id = f.id;
         if (desc && (at < 0 || !md_int(desc, at + 1, &id)))
            return air_error(c, "interface: member %s of the argument buffer %s has no "
                                "air.location_index", mname, ab->name ? ab->name : "unnamed");
         ab->members = reralloc(c->mem_ctx, ab->members, struct air_argbuf_member, n + 1);
         ab->members[n] = (struct air_argbuf_member) {
            .offset = off, .size = msize, .value = true, .kind = AIR_RESOURCE_CONSTANT_BUFFER,
            .metal_id = (unsigned)(base_id + id), .index = ~0u, .read = true,
            .name = mname, .type_name = mtype, .node = desc,
         };
         ab->num_members = n + 1;
         ab->values = true;
         continue;
      }

      /* A set inside a set. The member's descriptor would have a member table
       * of its own, reached through a pointer LOADED out of this one and then
       * walked -- which is the general pointer model and not this one.
       */
      if (md_key(desc, "air.indirect_buffer") >= 0)
         return air_error(c, "interface: member %s of the argument buffer %s is itself an "
                             "argument buffer", mname, ab->name ? ab->name : "unnamed");

      bool is_buffer = md_key(desc, "air.buffer") >= 0;
      bool is_texture = md_key(desc, "air.texture") >= 0;
      bool is_sampler = md_key(desc, "air.sampler") >= 0;
      if (is_buffer + is_texture + is_sampler != 1) {
         const char *what = descriptor_kind_key(desc);
         return air_error(c, "interface: member %s of the argument buffer %s is %s, and "
                             "this frontend binds a buffer, a texture or a sampler",
                          mname, ab->name ? ab->name : "unnamed",
                          is_buffer + is_texture + is_sampler > 1
                             ? "more than one kind at once"
                             : what ? what : "a kind this translator does not know");
      }

      int mli = md_key(desc, "air.location_index");
      uint64_t mid = 0, mspan = 1;
      if (mli < 0 || !md_int(desc, mli + 1, &mid))
         return air_error(c, "interface: member %s of the argument buffer %s has no "
                             "air.location_index", mname,
                          ab->name ? ab->name : "unnamed");
      /* An ARRAY of descriptors in one member: the shader could then pick one
       * at run time, which no resolution can do. Every one of Resident Evil
       * 4's 82 048 members spans exactly one index, so this is a guard on a
       * shape not yet seen rather than a gap with modules behind it.
       */
      if (md_int(desc, mli + 2, &mspan) && mspan != 1)
         return air_error(c, "interface: member %s of the argument buffer %s spans %u "
                             "descriptor indices", mname,
                          ab->name ? ab->name : "unnamed", (unsigned)mspan);

      enum air_resource_kind rk;
      unsigned addrspace;
      bool read = md_key(desc, "air.read") >= 0 || md_key(desc, "air.read_write") >= 0 ||
                  md_key(desc, "air.sample") >= 0;
      bool write = md_key(desc, "air.write") >= 0 || md_key(desc, "air.read_write") >= 0;

      if (is_buffer) {
         /* The member IS the pointer, and its address space is the only thing
          * that says whether the descriptor is a constant buffer or a device
          * one. A frontend that reused the direct-argument path unchanged
          * would read air.address_space, find none, and refuse at "a buffer in
          * address space 0" -- which is the better of the two ways to be
          * wrong.
          */
         uint64_t said = 0;
         md_key_int(desc, "air.address_space", &said);
         if (!mt && said != 1 && said != 2)
            return air_error(c, "interface: the buffer member %s of the argument buffer %s has "
                                "no address space, and the module does not declare the set's "
                                "struct type", mname, ab->name ? ab->name : "unnamed");
         if (mt && (mt->kind != AIR_TYPE_POINTER || (mt->addrspace != 1 && mt->addrspace != 2)))
            return air_error(c, "interface: the buffer member %s of the argument buffer "
                                "%s is not a device or constant pointer in the module's "
                                "struct type", mname, ab->name ? ab->name : "unnamed");
         addrspace = mt ? mt->addrspace : (unsigned)said;
         rk = addrspace == 1 ? AIR_RESOURCE_DEVICE_BUFFER : AIR_RESOURCE_CONSTANT_BUFFER;
      } else {
         /* A texture or a sampler arrives as the one-field `metal::texture2d`
          * / `metal::sampler` wrapper the CoreImage stitched functions take
          * (section 7.8), here as a struct member instead of a parameter and
          * with the handle LOADED rather than passed. Keyed on Apple's own
          * name, as the library wrapper is: "a struct with one pointer in it"
          * would quietly accept anything shaped alike.
          */
         if (mt && (mt->kind != AIR_TYPE_STRUCT || !mt->name ||
                    strncmp(mt->name, "struct.metal::", 14) || mt->num_members != 1 ||
                    mt->members[0]->kind != AIR_TYPE_POINTER))
            return air_error(c, "interface: the %s member %s of the argument buffer %s is "
                                "not one of Apple's one-field metal:: wrappers in the "
                                "module's struct type", is_sampler ? "sampler" : "texture",
                             mname, ab->name ? ab->name : "unnamed");
         addrspace = mt ? mt->members[0]->addrspace : is_sampler ? 2 : 1;
         rk = is_sampler ? AIR_RESOURCE_SAMPLER
                         : write ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE;
      }

      ab->members = reralloc(c->mem_ctx, ab->members, struct air_argbuf_member, n + 1);
      ab->members[n] = (struct air_argbuf_member) {
         .offset = off, .size = msize, .kind = rk, .metal_id = (unsigned)(base_id + mid), .index = ~0u,
         .addrspace = addrspace, .read = read, .write = write,
         .name = mname, .type_name = mtype, .node = desc,
      };
      ab->num_members = n + 1;
   }

   /* what the metadata does not name is padding, and padding is bytes */
   for (unsigned i = 0; i < (st ? st->num_members : 0); i++) {
      const struct air_type *pt = st->members[i];
      while (pt->kind == AIR_TYPE_ARRAY)
         pt = pt->elem;
      if (!named[i] && (pt->kind != AIR_TYPE_INT || pt->bits != 8))
         return air_error(c, "interface: the argument buffer %s declares %u members and its "
                             "struct type has %u", ab->name ? ab->name : "unnamed", ab->num_members,
                          st->num_members);
   }
   ralloc_free(named);
   return true;
}

/* Metal's argument buffer: `air.indirect_buffer`, one struct of descriptors
 * bound at one buffer index, which is how a Vulkan descriptor set reaches
 * Metal through SPIRV-Cross and how an MSL `[[id(n)]]` struct reaches it from
 * Metal itself. 7 620 of Resident Evil 4's 7 879 modules have one and 0 of
 * iOS 16.5's 671 do, so this is the one interface word that is invisible from
 * Apple's own libraries and is 97% of a game (docs/air.md section 8.2).
 *
 * The parameter does not become a buffer to read: it becomes a pointer of its
 * own class, and the member table built here is what a load through it
 * resolves against (argbuf_load). No address, no descriptor indirection, and
 * nothing of the `32bit_index_offset` model the rest of the frontend is built
 * on changes.
 */
static bool
translate_argument_buffer(struct air_ctx *c, const struct air_md *node, unsigned param)
{
   const char *name = md_key_str(node, "air.arg_name");
   const char *tn = md_key_str(node, "air.arg_type_name");

   int li = md_key(node, "air.location_index");
   uint64_t set_index = 0, span = 1, size = 0;
   if (li < 0 || !md_int(node, li + 1, &set_index))
      return air_error(c, "interface: an argument buffer (%s) with no air.location_index",
                       name ? name : "unnamed");
   if (md_int(node, li + 2, &span) && span != 1)
      return air_error(c, "interface: an argument buffer (%s) spanning %u buffer indices",
                       name ? name : "unnamed", (unsigned)span);
   md_key_int(node, "air.buffer_size", &size);

   const struct air_md *sti = md_key_node(node, "air.struct_type_info");
   if (!sti)
      return air_error(c, "interface: an argument buffer (%s) with no "
                          "air.struct_type_info, so nothing says what is in it",
                       name ? name : "unnamed");

   const struct air_type *st = NULL;
   if (tn) {
      char *sname = ralloc_asprintf(c->mem_ctx, "struct.%s", tn);
      st = named_struct(c->m, sname, sti);
   }
   /* Two sets at one Metal buffer index would have one record at draw time and
    * two sets of members wanting it. */
   for (unsigned i = 0; i < c->num_argbufs; i++)
      if (c->argbufs[i].metal_index == set_index)
         return air_error(c, "interface: two argument buffers at buffer index %u (%s and "
                             "%s)", (unsigned)set_index,
                          c->argbufs[i].name ? c->argbufs[i].name : "unnamed",
                          name ? name : "unnamed");

   c->argbufs = reralloc(c->mem_ctx, c->argbufs, struct air_argbuf, c->num_argbufs + 1);
   struct air_argbuf *ab = &c->argbufs[c->num_argbufs];
   *ab = (struct air_argbuf) {
      .metal_index = (unsigned)set_index, .size = (unsigned)size, .param = param,
      .name = name, .type_name = tn, .align = 8, .self = ~0u,
   };
   uint64_t align = 0;
   if (md_key_int(node, "air.arg_type_align_size", &align) && align >= 8 && align <= 256)
      ab->align = (unsigned)align;
   if (!argbuf_members(c, sti, st, ab, 0, 0))
      return false;
   /* eight bytes per member is what MTLArgumentEncoder writes and what the
    * runtime's encodedLength has to answer; a set whose declared size is not
    * that is a layout this frontend has not seen */
   if (!ab->values && size != 8ull * ab->num_members)
      return air_error(c, "interface: the argument buffer %s is %u bytes with %u members, "
                          "and this frontend knows the eight-bytes-per-member layout "
                          "only", name ? name : "unnamed", (unsigned)size,
                       ab->num_members);
   if (ab->values && st && size != air_type_alloc_size(c->m, st))
      return air_error(c, "interface: the argument buffer %s is %u bytes and its struct type %u",
                       name ? name : "unnamed", (unsigned)size, (unsigned)air_type_alloc_size(c->m, st));

   struct air_ptr p = { .class = AIR_PTR_ARGBUF, .binding = c->num_argbufs++ };
   c->params[param] = air_val_ptr(c, p);
   return true;
}

/* The flat per-kind index of every member of every argument buffer, and one
 * air_resource each.
 *
 * Why this is a decision and not a transcription: a member's own
 * `air.location_index` is Metal's `[[id(n)]]`, which is per set, so set 0's
 * member 0 and set 1's member 0 both say 0 and 237 of Resident Evil 4's
 * modules have two sets. One counter per kind in (set, member) order gives
 * each member a binding of its own, and `argbuf_set` / `argbuf_id` on the
 * resource keep the Metal name the application uses -- the runtime binds by
 * the first and the application names by the second.
 *
 * The counters start above the highest index a DIRECT argument of that kind
 * already took, so a member and an argument cannot land in one Gallium slot.
 * None of Resident Evil 4's 7 620 modules mixes the two -- those shaders have
 * no direct resources at all -- so this is the part of the allocation nothing
 * in reach exercises, and it is here because the collision it prevents would
 * be a draw over the wrong resource rather than an error.
 *
 * Called after every input is translated, so that the direct arguments are all
 * known, and before plan_globals, so that a shader's own `constexpr sampler`
 * still lands after the samplers the API binds.
 */
static void
allocate_argbuf_indices(struct air_ctx *c)
{
   unsigned next_buffer = 0, next_texture = 0, next_sampler = 0;
   for (unsigned i = 0; i < c->info->num_resources; i++) {
      const struct air_resource *r = &c->info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         next_buffer = MAX2(next_buffer, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE:
         next_texture = MAX2(next_texture, r->index + 1);
         break;
      case AIR_RESOURCE_SAMPLER:
         next_sampler = MAX2(next_sampler, r->index + 1);
         break;
      default:
         break;
      }
   }

   for (unsigned s = 0; s < c->num_argbufs; s++) {
      struct air_argbuf *ab = &c->argbufs[s];
      if (ab->values) {   /* beyond2lte: the set itself, for the values in it */
         ab->self = next_buffer++;
         struct air_resource *r = add_resource(c, AIR_RESOURCE_CONSTANT_BUFFER, ab->self, ab->size,
                                               true, false, ab->param, NULL);
         if (!r)
            return;
         r->name = ab->name;
         r->argbuf_set = ab->metal_index;
         r->argbuf_self = true;
         r->argbuf_size = ab->size;
         r->argbuf_align = ab->align;
      }
      for (unsigned k = 0; k < ab->num_members; k++) {
         struct air_argbuf_member *m = &ab->members[k];
         if (m->value) {
            struct air_resource *r = add_resource(c, m->kind, ~0u, 0, true, false, ab->param, m->node);
            if (!r)
               return;
            r->name = m->name;
            r->type_name = m->type_name;
            r->argbuf_set = ab->metal_index;
            r->argbuf_id = m->metal_id;
            r->argbuf_offset = (unsigned)m->offset;
            r->argbuf_size = ab->size;
            r->argbuf_align = ab->align;
            r->argbuf_value = true;
            continue;
         }
         switch (m->kind) {
         case AIR_RESOURCE_CONSTANT_BUFFER:
         case AIR_RESOURCE_DEVICE_BUFFER:
            m->index = next_buffer++;
            break;
         case AIR_RESOURCE_TEXTURE:
         case AIR_RESOURCE_IMAGE:
            m->index = next_texture++;
            break;
         default:
            m->index = next_sampler++;
            break;
         }
         struct air_resource *r = add_resource(c, m->kind, m->index, 0, m->read, m->write,
                                               ab->param, m->node);
         if (!r)
            return;   /* add_resource has said why */
         r->argbuf_set = ab->metal_index;
         r->argbuf_id = m->metal_id;
         r->argbuf_offset = (unsigned)m->offset;
         r->argbuf_size = ab->size;
         r->argbuf_align = ab->align;
      }
   }
   if (next_texture > 128 || next_buffer > 64 || next_sampler > 128)
      air_error(c, "interface: %u textures, %u buffers and %u samplers in this shader's argument buffers",
                next_texture, next_buffer, next_sampler);
}

/* beyond2lte: a load through a set at a plain value, as a load of the set's own bytes: true and *out. The
 * offset may be computed as long as it starts at a constant inside a value; a computed one with no
 * constant part is a value too if the set holds nothing else. */
static bool
argbuf_value_ptr(struct air_ctx *c, struct air_ptr ptr, struct air_ptr *out)
{
   const struct air_argbuf *ab = &c->argbufs[ptr.binding];
   uint64_t off = 0;
   bool all = true, inside = false;

   if (!ab->values || ab->self == ~0u)
      return false;
   if (ptr.offset && !nir_src_is_const(nir_src_for_ssa(ptr.offset))) {
      nir_scalar s = nir_get_scalar(ptr.offset, 0);
      if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_iadd) {
         for (unsigned i = 0; i < 2; i++) {
            nir_scalar k = nir_scalar_chase_alu_src(s, i);
            if (nir_scalar_is_const(k))
               off = nir_scalar_as_uint(k);
         }
      }
   } else if (ptr.offset) {
      off = nir_src_as_uint(nir_src_for_ssa(ptr.offset));
   }
   for (unsigned i = 0; i < ab->num_members; i++) {
      const struct air_argbuf_member *m = &ab->members[i];
      all &= m->value;
      inside |= m->value && off >= m->offset && off < m->offset + m->size;
   }
   if (!inside && !all)
      return false;
   *out = (struct air_ptr) {
      .class = AIR_PTR_UBO, .binding = ab->self, .offset = ptr.offset, .pointee = ptr.pointee,
   };
   return true;
}

/* A load through an argument-buffer pointer RESOLVES instead of loading: the
 * byte offset names a member, and the member's descriptor names a binding.
 *
 * Keying on the byte offset rather than on the member number is what makes the
 * three shapes SPIRV-Cross emits one case. A buffer member is the pointer
 * itself; a texture or sampler member is a one-field wrapper, and the
 * `getelementptr` into that wrapper adds zero bytes -- so the texture shape
 * resolves by the same lookup as the buffer shape, with nothing special about
 * it and no second path to keep right.
 */
static struct air_val *
argbuf_load(struct air_ctx *c, struct air_ptr ptr, const struct air_type *type)
{
   const struct air_argbuf *ab = &c->argbufs[ptr.binding];
   const char *abname = ab->name ? ab->name : "unnamed";

   uint64_t off = 0;
   if (ptr.offset) {
      if (!nir_src_is_const(nir_src_for_ssa(ptr.offset))) {
         air_error(c, "instruction: a load through the argument buffer %s at an offset "
                      "that is not constant, which is a descriptor chosen at run time",
                   abname);
         return NULL;
      }
      off = nir_src_as_uint(nir_src_for_ssa(ptr.offset));
   }

   const struct air_argbuf_member *m = NULL;
   for (unsigned i = 0; i < ab->num_members; i++)
      if (ab->members[i].offset == off)
         m = &ab->members[i];
   if (!m) {
      air_error(c, "instruction: a load from byte %u of the argument buffer %s, which "
                   "declares no member there", (unsigned)off, abname);
      return NULL;
   }

   /* A number read out of the set rather than a descriptor: Metal's
    * `constantDataAtIndex:`. Every member of this set is a resource -- that is
    * what argbuf_members checked -- so this is a load of a descriptor's bytes,
    * which are the runtime's 8-byte handle and mean nothing to a driver that
    * binds by index.
    */
   if (type->kind != AIR_TYPE_POINTER) {
      air_error(c, "instruction: a load of a value out of the argument buffer %s, whose "
                   "member %s at byte %u is a resource and has no bytes to read",
                abname, m->name ? m->name : "unnamed", (unsigned)off);
      return NULL;
   }

   /* The address space of the pointer the shader LOADS, against the one the
    * module's struct type declares for that member. The two come from
    * different records -- the load instruction's own result type and the
    * module's type table -- and either one alone would bind a constant buffer
    * as a device buffer without a word if it were wrong.
    */
   if (type->addrspace != m->addrspace) {
      air_error(c, "instruction: a pointer in address space %u loaded from member %s of "
                   "the argument buffer %s, which the module's struct type puts in "
                   "address space %u", type->addrspace, m->name ? m->name : "unnamed",
                abname, m->addrspace);
      return NULL;
   }

   struct air_ptr p = { .binding = m->index, .pointee = type->elem };
   switch (m->kind) {
   case AIR_RESOURCE_CONSTANT_BUFFER: p.class = AIR_PTR_UBO; break;
   case AIR_RESOURCE_DEVICE_BUFFER:   p.class = AIR_PTR_SSBO; break;
   case AIR_RESOURCE_SAMPLER:         p.class = AIR_PTR_SAMPLER; break;
   case AIR_RESOURCE_IMAGE:
      p.class = AIR_PTR_TEXTURE;
      p.is_image = true;
      break;
   default:
      p.class = AIR_PTR_TEXTURE;
      break;
   }
   return air_val_ptr(c, p);
}

static bool
translate_input(struct air_ctx *c, const struct air_md *node, unsigned *next_varying)
{
   uint64_t param;
   if (!md_int(node, 0, &param))
      return air_error(c, "interface: an input without a parameter number");
   if (param >= c->fn->num_args)
      return air_error(c, "interface: input for parameter %u of %u", (unsigned)param,
                       c->fn->num_args);
   const struct air_type *t = c->fn->args[param].type;

   /* resources */
   if (md_key(node, "air.buffer") >= 0) {
      uint64_t as = 0, index = 0, size = 0;
      md_key_int(node, "air.address_space", &as);
      md_key_int(node, "air.location_index", &index);
      md_key_int(node, "air.buffer_size", &size);
      bool read = md_key(node, "air.read") >= 0 || md_key(node, "air.read_write") >= 0;
      bool write = md_key(node, "air.write") >= 0 || md_key(node, "air.read_write") >= 0;

      struct air_ptr p = { .binding = index, .pointee = t->elem };
      enum air_resource_kind rk;
      switch (as) {
      case 1: p.class = AIR_PTR_SSBO; rk = AIR_RESOURCE_DEVICE_BUFFER; break;
      case 2: p.class = AIR_PTR_UBO; rk = AIR_RESOURCE_CONSTANT_BUFFER; break;
      case 3:
         p.class = AIR_PTR_SHARED;
         rk = AIR_RESOURCE_THREADGROUP_BUFFER;
         /* a threadgroup argument is sized at dispatch; its base is where the
          * previous ones end, which only the runtime knows. One is all the
          * corpus uses, so its base is zero and anything else is refused.
          */
         if (index != 0)
            return air_error(c, "interface: a second threadgroup buffer (index %u)",
                             (unsigned)index);
         break;
      default:
         return air_error(c, "interface: a buffer in address space %u", (unsigned)as);
      }
      add_resource(c, rk, index, size, read, write, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   if (md_key(node, "air.indirect_buffer") >= 0)
      return translate_argument_buffer(c, node, param);

   if (md_key(node, "air.texture") >= 0) {
      uint64_t index = 0;
      md_key_int(node, "air.location_index", &index);
      bool sample = md_key(node, "air.sample") >= 0;
      bool read = md_key(node, "air.read") >= 0;
      bool write = md_key(node, "air.write") >= 0 || md_key(node, "air.read_write") >= 0;
      /* A texture the shader writes is an image to Gallium, with its own
       * binding space; one it only samples or reads is a sampler view.
       */
      struct air_ptr p = {
         .class = AIR_PTR_TEXTURE,
         .binding = index,
         .is_image = write,
      };
      add_resource(c, write ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE, index, 0,
                   sample || read, write, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   if (md_key(node, "air.sampler") >= 0) {
      uint64_t index = 0;
      md_key_int(node, "air.location_index", &index);
      struct air_ptr p = { .class = AIR_PTR_SAMPLER, .binding = index };
      add_resource(c, AIR_RESOURCE_SAMPLER, index, 0, true, false, param, node);
      c->params[param] = air_val_ptr(c, p);
      return true;
   }

   /* system values */
   for (unsigned i = 0; i < ARRAY_SIZE(sysvals); i++) {
      if (md_key(node, sysvals[i].key) < 0)
         continue;
      nir_def *def = load_sysval(c, sysvals[i].sv);
      if (!def)
         return air_error(c, "interface: %s", sysvals[i].key);
      c->params[param] = air_val_ssa(c, fit(c, def, t));
      return true;
   }

   /* interpolated inputs of a fragment shader, and vertex attributes */
   if (md_key(node, "air.position") >= 0) {
      if (c->nir->info.stage == MESA_SHADER_FRAGMENT) {
         /* A position the shader does not read gets no input at all, and the order of
          * these two tests is the whole reason the test is here: every one of Apple's
          * seventeen texturedFragment* declares `float4 pos [[position]]` and marks it
          * air.arg_unused, so putting the position machinery before this check would
          * give all seventeen a dead varying slot and a dead FS_COORD property -- a
          * change to 17 shaders already compared pixel by pixel, bought for nothing.
          */
         if (md_key(node, "air.arg_unused") >= 0) {
            c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                        air_nir_bit_size(c, t)));
            return true;
         }
         /*
          * Metal's [[position]] in a fragment function is the window coordinate with
          * the origin at the TOP left, y down, and the pixel centre at a half-integer
          * -- which is what origin_upper_left plus !pixel_center_integer says in NIR.
          * NIR's default is OpenGL's bottom-left origin, so leaving these unset would
          * give every position-dependent Metal shader a y counted from the wrong edge.
          *
          * And the value is a SYSTEM-VALUE VARIABLE, not a bare nir_load_frag_coord,
          * because the two Gallium drivers this frontend feeds want opposite forms and
          * only one direction has a pass:
          *
          *   - freedreno sets pipe_caps.fs_position_is_sysval, and ir3 compile_asserts
          *     `slot != VARYING_SLOT_POS` in its fragment-input setup
          *     (ir3_compiler_nir.c): it will only take the intrinsic, which is what
          *     nir_lower_system_values turns this variable into;
          *   - softpipe does NOT set that cap, and nir_to_tgsi turns the intrinsic into
          *     ureg_DECL_system_value(TGSI_SEMANTIC_POSITION), which softpipe fills only
          *     for compute (sp_compute.c is the one writer of machine->SystemValue). A
          *     fragment shader therefore read (0,0,0,0) -- measured, not reasoned: a
          *     hand-written module returning its own position printed four zeros while
          *     the same module returning a constant printed the constant. Softpipe wants
          *     the position as an input varying, which only
          *     nir_lower_sysvals_to_varyings produces, and only from a variable.
          *
          * So the frontend emits the form spirv_to_nir emits, for the same reason, and
          * the consumer lowers it per its screen's cap (finalize_for_gallium).
          */
         nir_variable *var = nir_variable_create(c->nir, nir_var_system_value,
                                                 glsl_vec4_type(), "position");
         var->data.location = SYSTEM_VALUE_FRAG_COORD;
         var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
         nir_def *pos = nir_load_var(&c->b, var);
         c->params[param] = air_val_ssa(c, fit(c, pos, t));
         c->nir->info.fs.origin_upper_left = true;
         c->nir->info.fs.pixel_center_integer = false;
         /* nothing in this path calls nir_shader_gather_info, and nir_to_tgsi emits the
          * FS_COORD_ORIGIN property only for a shader whose info says it reads the
          * position -- without this the property is absent and softpipe falls back on
          * TGSI_FS_COORD_ORIGIN_UPPER_LEFT (0), which is the right answer by accident.
          */
         BITSET_SET(c->nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD);
         c->nir->info.inputs_read |= VARYING_BIT_POS;
         return true;
      }
      return air_error(c, "interface: air.position as an input of a %s shader",
                       gl_shader_stage_name(c->nir->info.stage));
   }

   /* Metal's `[[color(n)]]` argument to a fragment function: the value render target n
    * holds NOW, read inside the shader. That is framebuffer fetch, and Metal's name for
    * it is programmable blending.
    *
    * The modules say which feature it is rather than this being inferred from the name:
    * every one of the twenty in QuartzCore's library carries
    * `!"air.compile.framebuffer_fetch_enable"` among its `air.compile_options`, the
    * option Apple's compiler sets exactly when a fragment argument is `[[color(n)]]`.
    *
    * The shape is ONE integer after the key -- the target -- where the output form has
    * two, the second being the dual-source index:
    *
    *   output  !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", ...}
    *   input   !{i32 1, !"air.render_target", i32 2, !"air.arg_type_name", !"float", ...}
    *
    * so the two are read here and in translate_output at their own offsets, not through
    * one shared helper that would read a dual-source index out of an argument name.
    *
    * NIR's form of a framebuffer fetch is a READ OF THE OUTPUT: load_output carrying
    * io_semantics.fb_fetch_output, which is what nir_lower_io makes of a GLSL `inout`
    * colour and what nir_lower_blend emits for a blend it has to lower in software. The
    * intrinsic is built here directly instead of as a second nir_var_shader_out variable
    * at the same location, because both consumers of this frontend lower IO before the
    * backend sees it and two output variables at one location would take two driver
    * locations and two entries in ir3's output table for one attachment.
    *
    * It is read as FOUR 32-BIT FLOATS whatever the argument's type, and narrowed after:
    * nir_lower_fb_read -- the pass ir3 runs in ir3_nir_post_finalize -- rewrites
    * load_output into a txf_ms_fb whose destination is fixed at 4 x f32 and rewrites the
    * intrinsic's uses with it. So `float` (path_blit_frag's coverage mask) loses three
    * channels and `half4` (every _lph build) loses precision here, where the conversion
    * is visible, rather than silently inside the lowering.
    */
   int rt_in = md_key(node, "air.render_target");
   if (rt_in >= 0) {
      if (c->nir->info.stage != MESA_SHADER_FRAGMENT)
         return air_error(c, "interface: air.render_target as an input of a %s shader",
                          gl_shader_stage_name(c->nir->info.stage));
      /* An argument nothing reads must not turn the shader into a framebuffer-fetch
       * shader: info.fs.uses_fbfetch_output alone makes a6xx flush the pipeline per
       * overlapping primitive (fd6_emit.cc, build_prim_mode), and an unused argument
       * needs no value at all. None of the corpus's twenty is marked this way; the
       * order is here so that one would cost nothing rather than a flush.
       */
      if (md_key(node, "air.arg_unused") >= 0) {
         c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                     air_nir_bit_size(c, t)));
         return true;
      }
      uint64_t n = 0;
      if (!md_int(node, rt_in + 1, &n))
         return air_error(c, "interface: an air.render_target input without a target");
      if (n >= MAX_DRAW_BUFFERS)
         return air_error(c, "interface: air.render_target input %u", (unsigned)n);
      /* Only a float target. The lowering hands back floats converted from the
       * attachment's format, so an int4 or uint4 `[[color(n)]]` would arrive as the
       * wrong value rather than the wrong type -- and nothing would say so. The corpus
       * declares float4, half4 and float and nothing else, so the refusal is a guard on
       * a case not yet seen rather than a gap with modules behind it.
       */
      unsigned bits = air_nir_bit_size(c, t);
      if (!air_type_is_float(air_type_scalar(t)) || (bits != 16 && bits != 32)) {
         const char *tn = md_key_str(node, "air.arg_type_name");
         return air_error(c, "interface: an air.render_target input of type %s",
                          tn ? tn : "?");
      }

      nir_io_semantics sem = {
         .location = FRAG_RESULT_DATA0 + n,
         .num_slots = 1,
         .fb_fetch_output = true,
         /* Coherent, which is Metal's guarantee and not a safe default picked here: a
          * `[[color(n)]]` read sees what the primitives already drawn left behind, which
          * is the whole of how CoreAnimation blends a layer in place. On a6xx the flag
          * is what makes the GMEM path flush per overlap instead of not at all
          * (fd6_emit.cc); the sysmem path flushes either way.
          */
         .fb_fetch_output_coherent = true,
      };
      nir_def *fetched = nir_load_output(&c->b, 4, 32, nir_imm_int(&c->b, 0),
                                         .dest_type = nir_type_float32,
                                         .io_semantics = sem);
      unsigned want = air_nir_components(t);
      if (want < 4)
         fetched = nir_trim_vector(&c->b, fetched, want);
      if (bits == 16)
         fetched = nir_f2f16(&c->b, fetched);

      /* nir_shader_gather_info does not run on this path -- ir3 calls it only for a
       * binning variant -- so what it would have set from the intrinsic
       * (nir_gather_info.c) is set here. Without uses_fbfetch_output the draw gets no
       * flush at all and the read returns whatever the tile buffer happened to hold.
       */
      c->nir->info.outputs_read |= BITFIELD64_BIT(sem.location);
      c->nir->info.fs.uses_fbfetch_output = true;
      c->nir->info.fs.fbfetch_coherent = true;
      c->info->fbfetch_targets |= 1u << n;

      /* The layer the fetch reads is not this frontend's to choose, and it is
       * not safe by default, so it goes in the log rather than only in a
       * document. nir_lower_fb_read builds the coordinate as (x, y, layer)
       * with the layer from nir_load_layer_id, which ir3_nir_lower_layer_id
       * turns into a flat varying read of VARYING_SLOT_LAYER. If the pipeline's
       * vertex stage writes air.render_target_array_index, ir3_link_shaders
       * finds it by slot and the fetch reads the right layer; if nothing wrote
       * it, ir3_link_add skips the entry (regid(63, 0)) and the varying holds
       * whatever the VPC location held. Which of the two it is cannot be known
       * from this module -- the fragment shader is identical either way -- so
       * the condition is stated for whoever builds the pipeline.
       */
      air_note(c, "the framebuffer fetch reads its layer from VARYING_SLOT_LAYER, which "
                  "nir_lower_fb_read asks for and this module cannot write: for a LAYERED "
                  "render target the pipeline's vertex stage must write "
                  "air.render_target_array_index, or the fetch reads an undefined layer. "
                  "A single-layer target is unaffected -- there is no second layer in the "
                  "descriptor to reach");

      c->params[param] = air_val_ssa(c, fetched);
      return true;
   }

   if (md_key(node, "air.fragment_input") >= 0 || md_key(node, "air.vertex_input") >= 0 ||
       md_key(node, "air.stage_in") >= 0) {
      /* A vertex attribute and an interpolated varying are two different things
       * that AIR spells with keys in the same family, and only the one below is
       * a varying: it is linked to the stage before it, interpolated, and takes
       * its slot from the order it appears in. An attribute is fetched from a
       * vertex buffer at Metal's own index and has nothing to interpolate.
       */
      if (c->nir->info.stage == MESA_SHADER_VERTEX)
         return translate_vertex_attribute(c, node, param, t);
      unsigned slot = VARYING_SLOT_VAR0 + (*next_varying)++;
      const char *name = md_key_str(node, "air.arg_name");
      nir_variable *var = make_io_var(c, nir_var_shader_in, t, slot, name);
      var->data.driver_location = c->nir->num_inputs++;
      if (md_key(node, "air.flat") >= 0)
         var->data.interpolation = INTERP_MODE_FLAT;
      else if (md_key(node, "air.no_perspective") >= 0)
         var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      else
         var->data.interpolation = INTERP_MODE_SMOOTH;
      var->data.centroid = md_key(node, "air.centroid") >= 0;
      var->data.sample = md_key(node, "air.sample") >= 0;
      if (c->nir->info.stage == MESA_SHADER_FRAGMENT)
         add_varying(c, varying_link_name(node, "air.fragment_input"), slot, air_nir_components(t), node);
      c->params[param] = air_val_ssa(c, nir_load_var(&c->b, var));
      return true;
   }

   /* the one thing left that is not an error: an argument nothing reads */
   if (md_key(node, "air.arg_unused") >= 0) {
      c->params[param] = air_val_ssa(c, nir_undef(&c->b, air_nir_components(t),
                                                  air_nir_bit_size(c, t)));
      return true;
   }

   for (unsigned i = 0; i < node->num_ops; i++) {
      const char *s = md_str(node, i);
      if (s && !strncmp(s, "air.", 4) && strcmp(s, "air.arg_name") &&
          strcmp(s, "air.arg_type_name") && strcmp(s, "air.function_constant"))
         return air_error(c, "interface: input %s", s);
   }
   return air_error(c, "interface: an input with no key this translator knows");
}

static bool
translate_output(struct air_ctx *c, const struct air_md *node, unsigned field,
                 const struct air_type *t, unsigned *next_varying)
{
   unsigned location = ~0u, index = 0;
   const char *name = md_key_str(node, "air.arg_name");

   int rt = md_key(node, "air.render_target");
   if (rt >= 0) {
      uint64_t n = 0, dual = 0;
      md_int(node, rt + 1, &n);
      md_int(node, rt + 2, &dual);
      location = FRAG_RESULT_DATA0 + n;
      index = dual;
      c->info->num_render_targets = MAX2(c->info->num_render_targets, n + 1);
   } else if (md_key(node, "air.depth") >= 0) {
      location = FRAG_RESULT_DEPTH;
      const char *q = md_key_str(node, "air.depth_qualifier");
      c->nir->info.fs.depth_layout =
         !q || !strcmp(q, "air.any") ? FRAG_DEPTH_LAYOUT_ANY :
         !strcmp(q, "air.greater") ? FRAG_DEPTH_LAYOUT_GREATER :
         !strcmp(q, "air.less") ? FRAG_DEPTH_LAYOUT_LESS : FRAG_DEPTH_LAYOUT_UNCHANGED;
   } else if (md_key(node, "air.sample_mask") >= 0) {
      location = FRAG_RESULT_SAMPLE_MASK;
   } else if (md_key(node, "air.stencil") >= 0) {
      location = FRAG_RESULT_STENCIL;
   } else if (md_key(node, "air.position") >= 0) {
      location = VARYING_SLOT_POS;
   } else if (md_key(node, "air.point_size") >= 0) {
      location = VARYING_SLOT_PSIZ;
   } else if (md_key(node, "air.clip_distance") >= 0) {
      location = VARYING_SLOT_CLIP_DIST0;
   } else if (md_key(node, "air.render_target_array_index") >= 0) {
      location = VARYING_SLOT_LAYER;
   } else if (md_key(node, "air.viewport_array_index") >= 0) {
      location = VARYING_SLOT_VIEWPORT;
   } else if (md_key(node, "air.vertex_output") >= 0) {
      location = VARYING_SLOT_VAR0 + (*next_varying)++;
      add_varying(c, varying_link_name(node, "air.vertex_output"), location,
                  air_nir_components(t), node);
   } else {
      for (unsigned i = 0; i < node->num_ops; i++) {
         const char *s = md_str(node, i);
         if (s && !strncmp(s, "air.", 4) && strcmp(s, "air.arg_name") &&
             strcmp(s, "air.arg_type_name"))
            return air_error(c, "interface: output %s", s);
      }
      return air_error(c, "interface: an output with no key this translator knows");
   }

   /* beyond2lte: a clip distance arrives as an ARRAY of floats, whatever its
    * length (VectorKit's elevatedFill has one, elevatedStroke two). It becomes
    * one vec4 output with the rest zero, which clips nothing, and emit_return
    * fills it. rwa_render_create gives the fragment stage the other half: the
    * Mali has no clip planes, so the pixels past one are discarded there.
    */
   static const struct air_type vec4_elem = { .kind = AIR_TYPE_FLOAT };
   static const struct air_type vec4 = { .kind = AIR_TYPE_VECTOR, .count = 4,
                                         .elem = (struct air_type *)&vec4_elem };
   if (location == VARYING_SLOT_CLIP_DIST0) {
      unsigned n = t->kind == AIR_TYPE_ARRAY ? (unsigned)t->count : 1;
      const struct air_type *et = t->kind == AIR_TYPE_ARRAY ? t->elem : t;
      if (et->kind != AIR_TYPE_FLOAT || !n || n > 4)
         return air_error(c, "interface: %u clip distances, and this frontend has room for four floats", n);
      c->info->num_clip_distances = n;
      t = &vec4;
   }

   /* Any other output whose type is not a number has no varying here, and is
    * refused by name: air_type_scalar has no answer for an array.
    */
   if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_STRUCT) {
      const char *tn = md_key_str(node, "air.arg_type_name");
      if (t->kind == AIR_TYPE_ARRAY)
         return air_error(c, "interface: an output (%s), declared %s, that arrives as an "
                             "array of %u, which this frontend has no varying for",
                          name ? name : "unnamed", tn ? tn : "an aggregate",
                          (unsigned)t->count);
      return air_error(c, "interface: an output (%s), declared %s, that arrives as a "
                          "struct of %u members, which this frontend has no varying for",
                       name ? name : "unnamed", tn ? tn : "an aggregate", t->num_members);
   }

   nir_variable *var = make_io_var(c, nir_var_shader_out, t, location, name);
   var->data.index = index;
   var->data.driver_location = c->nir->num_outputs++;
   c->outputs[field].location = location;
   c->outputs[field].index = index;
   c->outputs[field].var = var;
   return true;
}

/* -- instructions ------------------------------------------------------- */

/* A load through a pointer this frontend could not resolve: load through BOTH
 * sides of the choice and select the values. That is the only form NIR has --
 * there is no select of pointers in the 32bit_index_offset model -- and it is
 * not free of consequence, so it is said out loud: both sides are read, so a
 * side that is not a valid place to read from is read anyway. In the shaders
 * that need this one side is a module constant array and the other a buffer
 * the pipeline binds, so both are readable; a pipeline that bound neither
 * would read a descriptor it did not set up.
 */
static nir_def *
load_through_choice(struct air_ctx *c, struct air_val *v, const struct air_type *t,
                    unsigned align)
{
   if (v->kind == AIR_VAL_PTR)
      return air_load_ptr(c, v->ptr, t, align);
   if (v->kind != AIR_VAL_PTR_SELECT) {
      air_error(c, "instruction: a load through something that is not a pointer");
      return NULL;
   }
   nir_def *a = load_through_choice(c, v->elems[0], t, align);
   nir_def *b = load_through_choice(c, v->elems[1], t, align);
   if (!a || !b)
      return NULL;
   air_note(c, "a pointer chosen at run time (`select` between two buffers): both sides "
               "are LOADED and the values selected, because NIR has no select of "
               "pointers -- so a side the pipeline left unbound is read anyway, and its "
               "value discarded");
   return nir_bcsel(&c->b, v->def, a, b);
}

static bool translate_indirect_call(struct air_ctx *c, const struct air_inst *in);

/* beyond2lte: the same place as another type, for a chosen pointer in both of its sides */
static struct air_val *
val_ptr_cast(struct air_ctx *c, struct air_val *v, const struct air_type *pointee)
{
   if (v->kind == AIR_VAL_PTR_SELECT)
      return air_val_ptr_select(c, v->def, val_ptr_cast(c, v->elems[0], pointee),
                                val_ptr_cast(c, v->elems[1], pointee));
   struct air_ptr p = v->ptr;
   p.pointee = pointee;
   return air_val_ptr(c, p);
}

/* beyond2lte: the same place `bytes` further on, for a chosen pointer in both of its sides */
static struct air_val *
val_ptr_add(struct air_ctx *c, struct air_val *v, uint64_t bytes)
{
   if (!bytes || !val_is_pointerish(v))
      return v;
   if (v->kind == AIR_VAL_PTR_SELECT)
      return air_val_ptr_select(c, v->def, val_ptr_add(c, v->elems[0], bytes), val_ptr_add(c, v->elems[1], bytes));
   return air_val_ptr(c, air_ptr_add(c, v->ptr, nir_imm_int(&c->b, bytes)));
}

nir_def *
air_load_at(struct air_ctx *c, struct air_val *p, uint64_t bytes, const struct air_type *type, unsigned align)
{
   return load_through_choice(c, val_ptr_add(c, p, bytes), type, align);
}

/* beyond2lte: member i of a struct or an array in memory: its type, where it is, and the alignment left there */
static const struct air_type *
member_in_memory(struct air_ctx *c, const struct air_type *t, unsigned i, unsigned align, uint64_t *off,
                 unsigned *member_align)
{
   const struct air_type *mt = t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem;
   *off = t->kind == AIR_TYPE_STRUCT ? air_struct_member_offset(c->m, t, i) : i * air_type_alloc_size(c->m, mt);
   if (!align)
      align = MAX2(air_type_abi_align(c->m, t), 1);
   *member_align = *off ? MIN2(align, (unsigned)(*off & -*off)) : align;
   return mt;
}

/* A load of any type. beyond2lte: of a struct or an array it is a tree of loads, one a member */
static struct air_val *
load_value(struct air_ctx *c, struct air_val *p, const struct air_type *t, unsigned align)
{
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      struct air_val *v = air_val_agg(c, n);
      for (unsigned i = 0; i < n; i++) {
         uint64_t off;
         unsigned ma;
         const struct air_type *mt = member_in_memory(c, t, i, align, &off, &ma);
         if (!(v->elems[i] = load_value(c, val_ptr_add(c, p, off), mt, ma)))
            return NULL;
      }
      return v;
   }
   if (is_function_pointer(t)) {
      t = &function_number_type;
      align = 4;
   }
   if (p->kind == AIR_VAL_PTR_SELECT) {
      nir_def *res = load_through_choice(c, p, t, align);
      return res ? air_val_ssa(c, res) : NULL;
   }
   if (p->kind != AIR_VAL_PTR)
      return air_error(c, "instruction: a load from something that is not a pointer"), NULL;
   /* beyond2lte: a texture or a sampler at program scope (bind_globals): the global holds the handle, and here the
    * global already is what the handle names */
   if (t->kind == AIR_TYPE_POINTER && (p->ptr.class == AIR_PTR_TEXTURE || p->ptr.class == AIR_PTR_SAMPLER))
      return p;
   /* B2L (B1L-0257): a pointer read back out of a local: the slot a store kept */
   if (t->kind == AIR_TYPE_POINTER && p->ptr.class == AIR_PTR_SCRATCH) {
      uint64_t off;
      struct b2l_ptr_slot *slot = b2l_scratch_const_offset(c, p, &off) ? b2l_find_ptr_slot(c, off) : NULL;
      if (!slot)
         return air_error(c, "instruction: a pointer loaded from a local nothing stored a pointer to"), NULL;
      if (slot->conflict)
         return air_error(c, "instruction: a pointer loaded from a local two different pointers were stored to"),
                NULL;
      if (slot->impl == c->b.impl)
         return slot->val;
      struct air_val *here = ptr_for_this_impl(c, slot->val);   /* beyond2lte: stored by another function */
      if (!here)
         air_error(c, "instruction: a pointer loaded from a local another function stored a computed one to");
      return here;
   }
   /* An argument buffer resolves before it loads: the byte offset names a
    * member and the member's descriptor names a binding, so this load
    * becomes a pointer and not an instruction.
    */
   struct air_ptr from = p->ptr;
   if (p->ptr.class == AIR_PTR_ARGBUF && !argbuf_value_ptr(c, p->ptr, &from))
      return argbuf_load(c, p->ptr, t);
   nir_def *res = air_load_ptr(c, from, t, align);
   return res ? air_val_ssa(c, res) : NULL;
}

/* beyond2lte: may a function's number be written there: only into memory nothing outside the shader reads */
static bool
private_memory(const struct air_val *p)
{
   return p->kind == AIR_VAL_PTR && (p->ptr.class == AIR_PTR_SCRATCH || p->ptr.class == AIR_PTR_SHARED);
}

/* A store of any type. beyond2lte: of a struct or an array, member by member; one that was never given a value
 * (padding, mostly) is not written */
static bool
store_value(struct air_ctx *c, struct air_val *p, struct air_val *v, const struct air_type *t, unsigned align)
{
   if (!v || v->kind == AIR_VAL_NONE)
      return true;
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      if (v->kind != AIR_VAL_AGG || v->num_elems != n)
         return air_error(c, "instruction: a store of an aggregate that was never built");
      for (unsigned i = 0; i < n; i++) {
         uint64_t off;
         unsigned ma;
         const struct air_type *mt = member_in_memory(c, t, i, align, &off, &ma);
         if (!store_value(c, val_ptr_add(c, p, off), v->elems[i], mt, ma))
            return false;
      }
      return true;
   }
   /* A POINTER stored into memory. There is nothing to write: a pointer in
    * this frontend is a resolution -- a binding and a byte offset decided
    * while translating -- and not an address, so it has no bytes. Naming
    * that here rather than letting air_get_ssa say "a pointer where a
    * number belongs" is the difference between a wall with a reason and a
    * wall with a symptom; the reason is in docs/air.md section 3.
    */
   if (val_is_pointerish(v)) {
      /* B2L (B1L-0257): into a local at a constant offset, the pointer is kept as a translation-time
       * slot (RenderBox's custom_fn keeps its texture in a RB::Layer local and reads it back). */
      uint64_t off;
      if (!b2l_scratch_const_offset(c, p, &off))
         return air_error(c, "instruction: a store of a pointer into memory, which this "
                             "frontend has no address to write");
      struct b2l_ptr_slot *slot = b2l_find_ptr_slot(c, off);
      if (!slot) {
         c->b2l_ptr_slots = reralloc(c->mem_ctx, c->b2l_ptr_slots, struct b2l_ptr_slot,
                                     c->b2l_num_ptr_slots + 1);
         slot = &c->b2l_ptr_slots[c->b2l_num_ptr_slots++];
         *slot = (struct b2l_ptr_slot){ .offset = off, .val = v, .impl = c->b.impl };
      } else if (slot->val != v && !(v->kind == AIR_VAL_PTR && slot->val->kind == AIR_VAL_PTR &&
                                     same_ptr(&v->ptr, &slot->val->ptr))) {
         slot->conflict = true;   /* two pointers: which one a load sees is a run-time question */
      }
      return true;
   }
   if (p->kind == AIR_VAL_PTR_SELECT)
      return air_error(c, "instruction: a store through a chosen pointer, which would "
                          "have to write both of them");
   if (p->kind != AIR_VAL_PTR)
      return air_error(c, "instruction: a store to something that is not a pointer");
   if (v->kind != AIR_VAL_SSA)
      return air_error(c, "instruction: a store of an aggregate where a number belongs");
   if (is_function_pointer(t)) {
      if (!private_memory(p))
         return air_error(c, "instruction: a store of a function's address into a buffer");
      align = 4;
   }
   return air_store_ptr(c, p->ptr, v->def, align);
}

static bool
gep_into(struct air_ctx *c, struct air_val *base, const struct air_inst *in,
         struct air_val **out)
{
   /* A getelementptr on a pointer CHOSEN at run time: the index goes into both
    * sides and the choice stays. Both sides have the same pointee type -- the
    * select that made the choice required it -- so this is one walk per side
    * and not a different offset on each.
    */
   if (base->kind == AIR_VAL_PTR_SELECT) {
      struct air_val *a = NULL, *b = NULL;
      if (!gep_into(c, base->elems[0], in, &a) ||
          !gep_into(c, base->elems[1], in, &b))
         return false;
      *out = air_val_ptr_select(c, base->def, a, b);
      return true;
   }
   if (base->kind != AIR_VAL_PTR)
      return air_error(c, "instruction: getelementptr on something that is not a "
                          "pointer");

   struct air_ptr p = base->ptr;
   const struct air_type *t = in->aux_type;

   /* index 0 steps over objects of the source type */
   uint64_t stride = air_type_alloc_size(c->m, t);
   uint64_t first_const;
   if (!air_const_uint(in->operands[1], &first_const) || first_const != 0) {
      nir_def *first = air_get_ssa(c, in->operands[1]);
      if (!first)
         return false;
      p = air_ptr_add(c, p, nir_imul_imm(&c->b, nir_u2u32(&c->b, first), stride));
   }

   for (unsigned i = 2; i < in->num_operands; i++) {
      nir_def *idx = air_get_ssa(c, in->operands[i]);
      if (!idx)
         return false;
      if (t->kind == AIR_TYPE_STRUCT) {
         uint64_t field;
         if (!air_const_uint(in->operands[i], &field))
            return air_error(c, "instruction: a struct field chosen at run time");
         unsigned n = field;
         if (n >= t->num_members)
            return air_error(c, "instruction: struct field %u of %u", n, t->num_members);
         uint64_t off = air_struct_member_offset(c->m, t, n);
         if (off)
            p = air_ptr_add(c, p, nir_imm_int(&c->b, off));
         t = t->members[n];
      } else if (t->kind == AIR_TYPE_ARRAY || t->kind == AIR_TYPE_VECTOR) {
         uint64_t es = t->kind == AIR_TYPE_ARRAY ? air_type_alloc_size(c->m, t->elem)
                                                 : MAX2(air_type_bit_size(t->elem) / 8, 1);
         p = air_ptr_add(c, p, nir_imul_imm(&c->b, nir_u2u32(&c->b, idx), es));
         t = t->elem;
      } else {
         return air_error(c, "instruction: getelementptr into a scalar");
      }
   }
   p.pointee = t;
   *out = air_val_ptr(c, p);
   return true;
}

static bool
translate_gep(struct air_ctx *c, const struct air_inst *in)
{
   struct air_val *base = air_get(c, in->operands[0]);
   if (!base)
      return false;
   struct air_val *res = NULL;
   if (!gep_into(c, base, in, &res))
      return false;
   air_set(c, &in->base, res);
   return true;
}

static bool
translate_binop(struct air_ctx *c, const struct air_inst *in)
{
   nir_def *x = air_get_ssa(c, in->operands[0]);
   nir_def *y = air_get_ssa(c, in->operands[1]);
   if (!x || !y)
      return false;
   bool is_float = air_type_is_float(air_type_scalar(in->base.type));
   nir_def *res;

   /* Metal compiles with fast math on, and the modules say so per
    * instruction. Without the flags the arithmetic must not be reassociated,
    * so the builder is told to keep it exact.
    */
   bool was_exact = c->b.exact;
   if (is_float)
      c->b.exact = !(in->flags & (AIR_FMF_UNSAFE_ALGEBRA | AIR_FMF_REASSOC));

   switch (in->sub) {
   case AIR_BINOP_ADD: res = is_float ? nir_fadd(&c->b, x, y) : nir_iadd(&c->b, x, y); break;
   case AIR_BINOP_SUB: res = is_float ? nir_fsub(&c->b, x, y) : nir_isub(&c->b, x, y); break;
   case AIR_BINOP_MUL: res = is_float ? nir_fmul(&c->b, x, y) : nir_imul(&c->b, x, y); break;
   case AIR_BINOP_UDIV: res = is_float ? nir_fdiv(&c->b, x, y) : nir_udiv(&c->b, x, y); break;
   case AIR_BINOP_SDIV: res = is_float ? nir_fdiv(&c->b, x, y) : nir_idiv(&c->b, x, y); break;
   case AIR_BINOP_UREM: res = is_float ? nir_frem(&c->b, x, y) : nir_umod(&c->b, x, y); break;
   case AIR_BINOP_SREM: res = is_float ? nir_frem(&c->b, x, y)   /* beyond2lte: written out, as softpipe has no irem */
                                        : nir_isub(&c->b, x, nir_imul(&c->b, nir_idiv(&c->b, x, y), y)); break;
   case AIR_BINOP_SHL: res = nir_ishl(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_LSHR: res = nir_ushr(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_ASHR: res = nir_ishr(&c->b, x, nir_u2u32(&c->b, y)); break;
   case AIR_BINOP_AND: res = nir_iand(&c->b, x, y); break;
   case AIR_BINOP_OR: res = nir_ior(&c->b, x, y); break;
   case AIR_BINOP_XOR: res = nir_ixor(&c->b, x, y); break;
   default:
      c->b.exact = was_exact;
      return air_error(c, "instruction: binary operator %u", in->sub);
   }
   c->b.exact = was_exact;
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

static bool
translate_cast(struct air_ctx *c, const struct air_inst *in)
{
   const struct air_type *dt = in->base.type;
   const struct air_type *st = in->operands[0]->type;

   if (in->sub == AIR_CAST_BITCAST && dt->kind == AIR_TYPE_POINTER) {
      struct air_val *v = air_get(c, in->operands[0]);
      if (v && v->kind == AIR_VAL_SSA && is_function_pointer(st) && is_function_pointer(dt)) {
         air_set(c, &in->base, v);
         return true;
      }
      if (!val_is_pointerish(v))
         return air_error(c, "instruction: a bitcast of something that is not a pointer");
      air_set(c, &in->base, val_ptr_cast(c, v, dt->elem));
      return true;
   }

   nir_def *x = air_get_ssa(c, in->operands[0]);
   if (!x)
      return false;
   unsigned bits = air_nir_bit_size(c, dt);
   nir_def *res;
   switch (in->sub) {
   case AIR_CAST_TRUNC:
      res = bits == 1 ? nir_i2b(&c->b, nir_iand_imm(&c->b, x, 1)) : nir_u2uN(&c->b, x, bits);
      break;
   case AIR_CAST_ZEXT:
      res = x->bit_size == 1 ? nir_b2iN(&c->b, x, bits) : nir_u2uN(&c->b, x, bits);
      break;
   case AIR_CAST_SEXT:
      res = x->bit_size == 1 ? nir_ineg(&c->b, nir_b2iN(&c->b, x, bits))
                             : nir_i2iN(&c->b, x, bits);
      break;
   case AIR_CAST_FPTOUI: res = nir_f2uN(&c->b, x, bits); break;
   case AIR_CAST_FPTOSI: res = nir_f2iN(&c->b, x, bits); break;
   case AIR_CAST_UITOFP:
      res = x->bit_size == 1 ? nir_b2fN(&c->b, x, bits) : nir_u2fN(&c->b, x, bits);
      break;
   case AIR_CAST_SITOFP:
      res = x->bit_size == 1 ? nir_fneg(&c->b, nir_b2fN(&c->b, x, bits))
                             : nir_i2fN(&c->b, x, bits);
      break;
   case AIR_CAST_FPTRUNC: res = nir_f2fN(&c->b, x, bits); break;
   case AIR_CAST_FPEXT: res = nir_f2fN(&c->b, x, bits); break;
   /* A bitcast moves no bits: it renames them. When the two types have the
    * same shape -- the same component count and the same component width --
    * the rename is a NIR `mov`, because a NIR def carries a width and a
    * component count and no notion of float or integer, so `i32 -> float` and
    * `<4 x i32> -> <4 x float>` are already the same def.
    *
    * When the shape differs the bits have to be redistributed between
    * components, and NIR has an operation for exactly one redistribution of
    * exactly one width: pack_32_2x16 and unpack_32_2x16. That is the whole of
    * what this corpus asks for, and the number is the reason this is two cases
    * and not a general repacker -- `tools/air/typecensus.py` over all 7 879 of
    * Resident Evil 4's modules, reading the types out of llvm-dis rather than
    * out of our own reader, finds 111 657 bitcasts of 14 distinct type pairs,
    * and the ONLY two that change shape are:
    *
    *     i32        -> <2 x half>    44 136 of them, in 2 927 modules
    *     <2 x half> -> i32            4 333 of them, in   688 modules
    *
    * with 0 shape-changing bitcasts in the whole 456-module system corpus.
    * There is no third shape to be found behind these, so the pair below is
    * not a sample of a family: it is the family. Anything else keeps a refusal
    * -- and one that names the two shapes, so that a third, if some other
    * library has one, arrives as an arithmetic fact instead of a mystery.
    *
    * The half/half-pair of an `i32` is how an HLSL `min16float2` reaches here
    * through SPIRV-Cross: the pair travels through the shader packed in one
    * 32-bit register and is unpacked where it is used.
    *
    * Keyed on the SHAPE and not on the AIR type names, deliberately. NIR's
    * SSA has no float at 32 bits that is distinct from an integer at 32 bits,
    * so `float -> <2 x half>` -- which this corpus does not contain -- is the
    * same bit movement as `i32 -> <2 x half>` and is right for the same
    * reason. What a case keyed on the names would buy is a refusal for a
    * module whose bits are being moved correctly.
    *
    * Which half goes where is little-endian, which is not a choice: LLVM lays
    * element 0 of a vector at the lowest address, so element 0 of the
    * `<2 x half>` is bits 0..15 of the `i32`, and `unpack_32_2x16` is defined
    * `dst.x = src0.x; dst.y = src0.x >> 16` -- the same halves in the same
    * order. Getting that backwards would not crash and would not look wrong:
    * both halves are still finite halves, so the shader would draw with every
    * pair of 16-bit values transposed. tools/air/loweringcheck.py gives the
    * two halves values that cannot be confused for each other (13 and 113, 1
    * and -2) and checks them twice -- against LLVM running the same module on
    * this processor, and against the four numbers written out in the case
    * list, which come from Python's own binary16 codec and so are not LLVM's
    * endianness restated. It also says what the transposed answer would have
    * been. The drawn reference is NOT available for these: softpipe's
    * nir_to_tgsi has no 16-bit arithmetic at all, with or without a bitcast.
    */
   case AIR_CAST_BITCAST: {
      unsigned dn = air_nir_components(dt), sn = air_nir_components(st);
      unsigned db = bits, sb = air_nir_bit_size(c, st);
      if (dn == sn && db == sb)
         res = nir_mov(&c->b, x);
      else if (sn == 1 && sb == 32 && dn == 2 && db == 16)
         res = nir_unpack_32_2x16(&c->b, x);
      else if (sn == 2 && sb == 16 && dn == 1 && db == 32)
         res = nir_pack_32_2x16(&c->b, x);
      else if (sn * sb == dn * db && sb >= 8 && db >= 8 && dn <= NIR_MAX_VEC_COMPONENTS)
         res = nir_extract_bits(&c->b, &x, 1, 0, dn, db);   /* B2L (B1L-0352): any repacking of as many bits */
      else
         return air_error(c, "instruction: a bitcast from %u x %u bits to %u x %u bits, "
                             "which is a repacking this frontend does not do",
                          sn, sb, dn, db);
      break;
   }
   default:
      return air_error(c, "instruction: cast %u", in->sub);
   }
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

/* beyond2lte: `buffer == nullptr`, how VFX's custom_mesh_vert (the Weather wallpaper) asks whether an
 * optional buffer is bound. A pointer here is a binding and not an address, so the question put to the
 * GPU is the bound size: the runtime binds an optional buffer the caller left out with a size of 0.
 * What the shader made itself is never null. Sets *done when the comparison was one of these.
 */
static bool
compare_with_null(struct air_ctx *c, const struct air_inst *in, bool *done)
{
   *done = false;
   if ((in->sub != AIR_ICMP_EQ && in->sub != AIR_ICMP_NE) ||
       in->operands[0]->type->kind != AIR_TYPE_POINTER)
      return true;
   struct air_val *x = air_get(c, in->operands[0]), *y = air_get(c, in->operands[1]);
   if (!x || !y)
      return false;
   if (x->kind != AIR_VAL_PTR || y->kind != AIR_VAL_PTR)
      return true;
   const struct air_ptr *p = x->ptr.class == AIR_PTR_NONE ? &y->ptr : &x->ptr;
   if (x->ptr.class != AIR_PTR_NONE && y->ptr.class != AIR_PTR_NONE)
      return true;

   nir_def *null;
   switch (p->class) {
   case AIR_PTR_NONE:
      null = nir_imm_true(&c->b);
      break;
   case AIR_PTR_SHARED:
   case AIR_PTR_SCRATCH:
   case AIR_PTR_CONSTANT_DATA:
      null = nir_imm_false(&c->b);
      break;
   case AIR_PTR_UBO:
   case AIR_PTR_SSBO: {
      enum air_resource_kind kind = p->class == AIR_PTR_UBO ? AIR_RESOURCE_CONSTANT_BUFFER
                                                            : AIR_RESOURCE_DEVICE_BUFFER;
      nir_def *index = nir_imm_int(&c->b, p->binding);
      for (unsigned i = 0; i < c->info->num_resources; i++)
         if (c->info->resources[i].kind == kind && c->info->resources[i].index == p->binding)
            c->info->resources[i].optional = true;
      null = nir_ieq_imm(&c->b, p->class == AIR_PTR_UBO ? nir_get_ubo_size(&c->b, 32, index)
                                                        : nir_get_ssbo_size(&c->b, index), 0);
      break;
   }
   default:
      return true;
   }
   air_set(c, &in->base, air_val_ssa(c, in->sub == AIR_ICMP_EQ ? null : nir_inot(&c->b, null)));
   *done = true;
   return true;
}

static bool
translate_cmp(struct air_ctx *c, const struct air_inst *in)
{
   bool done;
   if (!compare_with_null(c, in, &done))
      return false;
   if (done)
      return true;
   nir_def *x = air_get_ssa(c, in->operands[0]);
   nir_def *y = air_get_ssa(c, in->operands[1]);
   if (!x || !y)
      return false;
   nir_def *res;
   switch (in->sub) {
   /* NaN never appears in these shaders (nnan is set on every one), so the
    * ordered and unordered forms of a comparison are the same comparison;
    * what differs is only the answer when an operand is NaN.
    */
   case AIR_FCMP_OEQ: case AIR_FCMP_UEQ: res = nir_feq(&c->b, x, y); break;
   case AIR_FCMP_ONE: case AIR_FCMP_UNE: res = nir_fneu(&c->b, x, y); break;
   case AIR_FCMP_OGT: case AIR_FCMP_UGT: res = nir_flt(&c->b, y, x); break;
   case AIR_FCMP_OGE: case AIR_FCMP_UGE: res = nir_fge(&c->b, x, y); break;
   case AIR_FCMP_OLT: case AIR_FCMP_ULT: res = nir_flt(&c->b, x, y); break;
   case AIR_FCMP_OLE: case AIR_FCMP_ULE: res = nir_fge(&c->b, y, x); break;
   case AIR_FCMP_ORD: res = nir_iand(&c->b, nir_feq(&c->b, x, x), nir_feq(&c->b, y, y)); break;
   case AIR_FCMP_UNO: res = nir_ior(&c->b, nir_fneu(&c->b, x, x), nir_fneu(&c->b, y, y)); break;
   case AIR_FCMP_FALSE: res = nir_imm_false(&c->b); break;
   case AIR_FCMP_TRUE: res = nir_imm_true(&c->b); break;
   case AIR_ICMP_EQ: res = nir_ieq(&c->b, x, y); break;
   case AIR_ICMP_NE: res = nir_ine(&c->b, x, y); break;
   case AIR_ICMP_UGT: res = nir_ult(&c->b, y, x); break;
   case AIR_ICMP_UGE: res = nir_uge(&c->b, x, y); break;
   case AIR_ICMP_ULT: res = nir_ult(&c->b, x, y); break;
   case AIR_ICMP_ULE: res = nir_uge(&c->b, y, x); break;
   case AIR_ICMP_SGT: res = nir_ilt(&c->b, y, x); break;
   case AIR_ICMP_SGE: res = nir_ige(&c->b, x, y); break;
   case AIR_ICMP_SLT: res = nir_ilt(&c->b, x, y); break;
   case AIR_ICMP_SLE: res = nir_ige(&c->b, y, x); break;
   default:
      return air_error(c, "instruction: comparison %u", in->sub);
   }
   air_set(c, &in->base, air_val_ssa(c, res));
   return true;
}

/* B2L (B1L-0084): the value of a def that is an expression of constants, component by component */
static bool
b2l_eval_const(nir_def *def, nir_const_value *out, unsigned depth)
{
   if (depth > 24 || def->num_components > NIR_MAX_VEC_COMPONENTS)
      return false;
   nir_instr *ins = def->parent_instr;
   if (ins->type == nir_instr_type_load_const) {
      nir_load_const_instr *lc = nir_instr_as_load_const(ins);
      for (unsigned k = 0; k < def->num_components; k++)
         out[k] = lc->value[k];
      return true;
   }
   /* a function constant reaches a condition through the program-scope variable the static initializer copied it
    * into: a load_scratch at a fixed offset is the value of the one store at that offset in the function, when there
    * is exactly one, no store at an unknown or overlapping offset, and the stored value is itself known */
   if (ins->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *ld = nir_instr_as_intrinsic(ins);
      if (ld->intrinsic != nir_intrinsic_load_scratch || !nir_src_is_const(ld->src[0]))
         return false;
      uint64_t off = nir_src_as_uint(ld->src[0]);
      uint64_t size = def->num_components * MAX2(def->bit_size / 8, 1);
      nir_function_impl *impl = nir_cf_node_get_function(&ins->block->cf_node);
      nir_intrinsic_instr *only = NULL;
      unsigned n = 0;
      nir_foreach_block_unstructured(blk, impl) {
         nir_foreach_instr(i2, blk) {
            if (i2->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *st = nir_instr_as_intrinsic(i2);
            if (st->intrinsic != nir_intrinsic_store_scratch)
               continue;
            if (!nir_src_is_const(st->src[1]))
               return false;
            uint64_t so = nir_src_as_uint(st->src[1]);
            uint64_t ss = st->src[0].ssa->num_components * MAX2(st->src[0].ssa->bit_size / 8, 1);
            if (so == off && ss == size) {
               only = st;
               n++;
            } else if (so < off + size && off < so + ss) {
               return false;
            }
         }
      }
      if (n != 1 || only->src[0].ssa->bit_size != def->bit_size ||
          only->src[0].ssa->num_components != def->num_components)
         return false;
      return b2l_eval_const(only->src[0].ssa, out, depth + 1);
   }
   if (ins->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_instr_as_alu(ins);
   const nir_op_info *info = &nir_op_infos[alu->op];
   nir_const_value srcv[NIR_MAX_VEC_COMPONENTS][NIR_MAX_VEC_COMPONENTS];
   nir_const_value *srcs[NIR_MAX_VEC_COMPONENTS];
   unsigned bit_size = 0;
   if (!nir_alu_type_get_type_size(info->output_type))
      bit_size = alu->def.bit_size;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      nir_const_value whole[NIR_MAX_VEC_COMPONENTS];
      if (!b2l_eval_const(alu->src[i].src.ssa, whole, depth + 1))
         return false;
      if (bit_size == 0 && !nir_alu_type_get_type_size(info->input_types[i]))
         bit_size = alu->src[i].src.ssa->bit_size;
      unsigned n = nir_ssa_alu_instr_src_components(alu, i);
      for (unsigned j = 0; j < n; j++)
         srcv[i][j] = whole[alu->src[i].swizzle[j]];
      srcs[i] = srcv[i];
   }
   if (bit_size == 0)
      bit_size = 32;
   nir_eval_const_opcode(alu->op, out, alu->def.num_components, bit_size, srcs, 0);
   return true;
}

/* B2L (B1L-0084): the empty levels of an insertvalue's path, made from the aggregate's type */
static void
b2l_agg_make_path(struct air_ctx *c, struct air_val **root, const struct air_type *t, const uint32_t *idx,
                  unsigned n)
{
   struct air_val **slot = root;
   for (unsigned i = 0; i < n && t; i++) {
      unsigned count = t->kind == AIR_TYPE_STRUCT ? t->num_members :
                       t->kind == AIR_TYPE_ARRAY ? (unsigned)t->count : 0;
      if (!count)
         return;
      if (!*slot || (*slot)->kind == AIR_VAL_NONE)
         *slot = air_val_agg(c, count);
      if ((*slot)->kind != AIR_VAL_AGG || idx[i] >= (*slot)->num_elems)
         return;
      const struct air_type *next = t->kind == AIR_TYPE_STRUCT ? t->members[idx[i]] : t->elem;
      slot = &(*slot)->elems[idx[i]];
      t = next;
   }
}

/* an aggregate value's field, by the index path of extract/insertvalue */
static struct air_val **
agg_slot(struct air_ctx *c, struct air_val *agg, const uint32_t *idx, unsigned n)
{
   /* extractvalue and insertvalue always carry at least one index. Without this
    * the loop below never runs and the function returns the address of its own
    * parameter -- which gcc points out (-Wreturn-local-addr) and which would be
    * a write through a dead stack slot if anything ever took the path.
    */
   if (!n) {
      air_error(c, "instruction: an aggregate access with no index");
      return NULL;
   }
   struct air_val **slot = &agg;
   for (unsigned i = 0; i < n; i++) {
      if (!*slot || (*slot)->kind != AIR_VAL_AGG || idx[i] >= (*slot)->num_elems) {
         air_error(c, "instruction: an aggregate index out of its value");
         return NULL;
      }
      slot = &(*slot)->elems[idx[i]];
   }
   return slot;
}

static struct air_val *
clone_val(struct air_ctx *c, const struct air_val *v)
{
   if (!v)
      return NULL;
   struct air_val *n = rzalloc(c->mem_ctx, struct air_val);
   *n = *v;
   if (v->kind == AIR_VAL_AGG) {
      n->elems = rzalloc_array(c->mem_ctx, struct air_val *, MAX2(v->num_elems, 1));
      for (unsigned i = 0; i < v->num_elems; i++)
         n->elems[i] = clone_val(c, v->elems[i]);
   }
   return n;
}

/* What a value turned out to be, for a message that has to be read without the
 * module in hand. A refusal that only says "not constant" sends the reader to
 * llvm-dis to find out which of six things it was, and the three kernels that
 * stopped on a shuffle mask cost exactly that detour.
 */
static const char *
air_value_kind_name(const struct air_value *v)
{
   if (!v)
      return "nothing";
   const struct air_constant *c = air_value_as_constant(v);
   if (!c) {
      switch (v->kind) {
      case AIR_VALUE_GLOBAL:      return "a global";
      case AIR_VALUE_FUNCTION:    return "a function";
      case AIR_VALUE_ARGUMENT:    return "a function argument";
      case AIR_VALUE_INSTRUCTION: return "an instruction";
      case AIR_VALUE_METADATA:    return "metadata";
      default:                    return "a value of an unknown kind";
      }
   }
   switch (c->ckind) {
   case AIR_CONST_INT:       return "an integer";
   case AIR_CONST_FLOAT:     return "a float";
   case AIR_CONST_NULL:      return "zeroinitializer";
   case AIR_CONST_UNDEF:     return "undef";
   case AIR_CONST_POISON:    return "poison";
   case AIR_CONST_AGGREGATE: return "an aggregate of constants";
   case AIR_CONST_DATA:      return "a vector of plain integers";
   case AIR_CONST_EXPR:      return "a constant expression";
   }
   return "a constant of an unknown kind";
}

static bool
translate_instruction(struct air_ctx *c, const struct air_inst *in)
{
   switch (in->op) {
   case AIR_OP_BINOP:
      return translate_binop(c, in);
   case AIR_OP_UNOP: {
      nir_def *x = air_get_ssa(c, in->operands[0]);
      if (!x)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_fneg(&c->b, x)));
      return true;
   }
   case AIR_OP_CAST:
      return translate_cast(c, in);
   case AIR_OP_CMP:
      return translate_cmp(c, in);
   case AIR_OP_GEP:
      return translate_gep(c, in);
   case AIR_OP_SELECT: {
      /* A select between two POINTERS, which the GL-on-Metal uber shaders use
       * to fall back on a module constant array when the pipeline bound no
       * buffer. It is not a number, so it cannot be a bcsel here; the choice
       * is kept and made where the pointer is loaded through.
       */
      struct air_val *pa = air_get(c, in->operands[1]);
      struct air_val *pb = air_get(c, in->operands[2]);
      if (!pa || !pb)
         return false;
      if (val_is_pointerish(pa) || val_is_pointerish(pb)) {
         if (!val_is_pointerish(pa) || !val_is_pointerish(pb))
            return air_error(c, "instruction: a select between a pointer and "
                                "something that is not one");
         /* A choice between two members of an argument buffer cannot be kept
          * the way a choice between two buffers can: AIR_VAL_PTR_SELECT loads
          * both sides and selects the values, and a texture or a sampler is
          * not a value to load. Two names for ONE member is no choice at all
          * and is answered; anything else is refused rather than drawn over
          * whichever of the two the code happened to take.
          */
         if ((pa->kind == AIR_VAL_PTR && pa->ptr.class == AIR_PTR_ARGBUF) ||
             (pb->kind == AIR_VAL_PTR && pb->ptr.class == AIR_PTR_ARGBUF)) {
            if (pa->kind == AIR_VAL_PTR && pb->kind == AIR_VAL_PTR &&
                same_ptr(&pa->ptr, &pb->ptr)) {
               air_set(c, &in->base, pa);
               return true;
            }
            return air_error(c, "instruction: a select between two different places in "
                                "an argument buffer");
         }
         nir_def *pc = air_get_ssa(c, in->operands[0]);
         if (!pc)
            return false;
         if (pc->num_components != 1)
            return air_error(c, "instruction: a vector select between pointers");
         nir_const_value cv[NIR_MAX_VEC_COMPONENTS];   /* B2L (B1L-0084): a condition known now picks now */
         if (b2l_eval_const(pc, cv, 0)) {
            air_set(c, &in->base, nir_const_value_as_uint(cv[0], pc->bit_size) ? pa : pb);
            return true;
         }
         air_set(c, &in->base, air_val_ptr_select(c, pc, pa, pb));
         return true;
      }
      nir_def *cond = air_get_ssa(c, in->operands[0]);
      nir_def *x = air_get_ssa(c, in->operands[1]);
      nir_def *y = air_get_ssa(c, in->operands[2]);
      if (!cond || !x || !y)
         return false;
      if (cond->num_components > 1 && cond->num_components != x->num_components)
         return air_error(c, "instruction: a select whose condition does not match its values");
      air_set(c, &in->base, air_val_ssa(c, nir_bcsel(&c->b, cond, x, y)));
      return true;
   }
   case AIR_OP_EXTRACTELT: {
      nir_def *v = air_get_ssa(c, in->operands[0]);
      nir_def *i = air_get_ssa(c, in->operands[1]);
      if (!v || !i)
         return false;
      air_set(c, &in->base, air_val_ssa(c, nir_vector_extract(&c->b, v, nir_u2u32(&c->b, i))));
      return true;
   }
   case AIR_OP_INSERTELT: {
      nir_def *v = air_get_ssa(c, in->operands[0]);
      nir_def *x = air_get_ssa(c, in->operands[1]);
      nir_def *i = air_get_ssa(c, in->operands[2]);
      if (!v || !x || !i)
         return false;
      if (!nir_src_is_const(nir_src_for_ssa(i))) {   /* B2L (B1L-0084) */
         air_set(c, &in->base, air_val_ssa(c, nir_vector_insert(&c->b, v, x, nir_u2u32(&c->b, i))));
         return true;
      }
      air_set(c, &in->base,
              air_val_ssa(c, nir_vector_insert_imm(&c->b, v, x,
                                                   nir_src_as_uint(nir_src_for_ssa(i)))));
      return true;
   }
   case AIR_OP_SHUFFLEVEC: {
      nir_def *x = air_get_ssa(c, in->operands[0]);
      nir_def *y = air_get_ssa(c, in->operands[1]);
      struct air_val *mv = air_get(c, in->operands[2]);
      if (!x || !y || !mv)
         return false;
      unsigned n = air_nir_components(in->base.type);
      nir_def *comps[NIR_MAX_VEC_COMPONENTS];
      if (n > NIR_MAX_VEC_COMPONENTS)
         return air_error(c, "instruction: a shuffle of %u components", n);
      /* the mask is a constant vector, or zeroinitializer, or undef */
      const struct air_constant *mk = air_value_as_constant(in->operands[2]);
      for (unsigned i = 0; i < n; i++) {
         int64_t sel = 0;
         bool undef = false;
         if (mk && mk->ckind == AIR_CONST_DATA && i < mk->num_elems) {
            sel = (int32_t)mk->data[i];
         } else if (mk && mk->ckind == AIR_CONST_AGGREGATE && i < mk->num_elems) {
            const struct air_constant *e = air_value_as_constant(mk->elems[i]);
            /* The mask is an aggregate rather than plain data whenever a lane
             * is poison, so <i32 0, i32 poison, ...> -- what a Metal
             * half2-to-half4 widening compiles to -- mixes LLVM's two
             * spellings of a constant integer. air_const_uint reads both; this
             * code used to test ckind == AIR_CONST_INT by hand instead, which
             * is the whole bug.
             */
            uint64_t lane = 0;
            bool have = air_const_uint(mk->elems[i], &lane);
            if (!e || (!have && e->ckind != AIR_CONST_UNDEF &&
                       e->ckind != AIR_CONST_POISON))
               return air_error(c, "instruction: element %u of a shuffle mask is %s",
                                i, air_value_kind_name(mk->elems[i]));
            undef = !have;
            sel = have ? (int32_t)lane : 0;
         } else if (mk && (mk->ckind == AIR_CONST_NULL)) {
            sel = 0;
         } else if (mk && (mk->ckind == AIR_CONST_UNDEF || mk->ckind == AIR_CONST_POISON)) {
            undef = true;
         } else {
            return air_error(c, "instruction: a shuffle mask that is %s, with %u of the "
                                "%u elements it needs",
                             air_value_kind_name(in->operands[2]),
                             mk ? mk->num_elems : 0, n);
         }
         if (undef) {
            comps[i] = nir_undef(&c->b, 1, x->bit_size);
         } else if (sel < x->num_components) {
            comps[i] = nir_channel(&c->b, x, sel);
         } else if (sel - x->num_components < y->num_components) {
            comps[i] = nir_channel(&c->b, y, sel - x->num_components);
         } else {
            return air_error(c, "instruction: a shuffle index past its inputs");
         }
      }
      air_set(c, &in->base, air_val_ssa(c, nir_vec(&c->b, comps, n)));
      return true;
   }
   case AIR_OP_EXTRACTVAL: {
      struct air_val *agg = air_get(c, in->operands[0]);
      if (!agg)
         return false;
      struct air_val **slot = agg_slot(c, agg, in->indices, in->num_indices);
      if (!slot)
         return false;
      if (!*slot) {
         /* a field of an undef aggregate */
         air_set(c, &in->base,
                 air_val_ssa(c, nir_undef(&c->b, air_nir_components(in->base.type),
                                          air_nir_bit_size(c, in->base.type))));
         return true;
      }
      air_set(c, &in->base, *slot);
      return true;
   }
   case AIR_OP_INSERTVAL: {
      struct air_val *agg = air_get(c, in->operands[0]);
      struct air_val *val = air_get(c, in->operands[1]);
      if (!agg || !val)
         return false;
      struct air_val *copy = clone_val(c, agg);
      b2l_agg_make_path(c, &copy, in->operands[0]->type, in->indices, in->num_indices);   /* B2L (B1L-0084) */
      struct air_val **slot = agg_slot(c, copy, in->indices, in->num_indices);
      if (!slot)
         return false;
      *slot = val;
      air_set(c, &in->base, copy);
      return true;
   }
   case AIR_OP_FREEZE:
      air_set(c, &in->base, air_get(c, in->operands[0]));
      return c->error[0] == 0;
   case AIR_OP_ALLOCA: {
      uint64_t count;
      if (!air_const_uint(in->operands[0], &count))
         return air_error(c, "instruction: an alloca of a run-time size");
      /* A local holding a POINTER. Scratch memory cannot hold one -- a pointer
       * here is a resolution and not bytes -- so it becomes a translation-time
       * slot instead, when and only when that is sound: see AIR_VAL_SLOT. The
       * two GL-on-Metal fragment shaders store their last two buffer arguments
       * into such a local and never read them back, which LLVM left behind and
       * which used to stop the module at "a pointer where a number belongs".
       */
      uint64_t size = air_type_alloc_size(c->m, in->aux_type) * count;
      unsigned align = MAX2(in->align, air_type_abi_align(c->m, in->aux_type));
      c->scratch_size = ALIGN_POT(c->scratch_size, MAX2(align, 1));
      struct air_ptr p = {
         .class = AIR_PTR_SCRATCH,
         .offset = nir_imm_int(&c->b, c->scratch_size),
         .pointee = in->aux_type,
      };
      c->scratch_size += size;
      air_set(c, &in->base, air_val_ptr(c, p));
      return true;
   }
   case AIR_OP_LOAD: {
      struct air_val *p = air_get(c, in->operands[0]);
      struct air_val *v = p ? load_value(c, p, in->base.type, in->align) : NULL;
      if (!v)
         return false;
      air_set(c, &in->base, v);
      return true;
   }
   case AIR_OP_STORE: {
      struct air_val *p = air_get(c, in->operands[1]);
      struct air_val *v = p ? air_get(c, in->operands[0]) : NULL;
      return v && store_value(c, p, v, in->operands[0]->type, in->align);
   }
   case AIR_OP_CALL: {
      const struct air_value *callee = in->operands[0];
      if (callee->kind != AIR_VALUE_FUNCTION || !callee->name)
         return translate_indirect_call(c, in);
      return air_translate_call(c, in, callee->name);
   }
   case AIR_OP_RET:
   case AIR_OP_BR:
   case AIR_OP_SWITCH:
   case AIR_OP_UNREACHABLE:
   case AIR_OP_PHI:
      return true; /* handled by the CFG walk */
   default:
      return air_error(c, "instruction: opcode %u", in->op);
   }
}

/* -- the CFG ------------------------------------------------------------ */

static nir_block *
nir_block_of(struct air_ctx *c, const struct air_block *b)
{
   struct hash_entry *e = _mesa_hash_table_search(c->blocks, b);
   if (e)
      return e->data;
   nir_block *n = nir_block_create(c->nir);
   exec_list_push_tail(&c->b.impl->body, &n->cf_node.node);
   n->cf_node.parent = &c->b.impl->cf_node;
   _mesa_hash_table_insert(c->blocks, b, n);
   return n;
}

/* beyond2lte: the numbers of a returned struct, through the out-parameters, in the order of ret_leaves */
static bool
store_returned(struct air_ctx *c, const struct air_val *v, const struct air_type *t, unsigned *at)
{
   bool given = v && v->kind != AIR_VAL_NONE;
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      if (given && (v->kind != AIR_VAL_AGG || v->num_elems != n))
         return air_error(c, "instruction: a returned struct that was never built, "
                             "from a function called in the module");
      for (unsigned i = 0; i < n; i++)
         if (!store_returned(c, given ? v->elems[i] : NULL, t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem, at))
            return false;
      return true;
   }
   if (!ret_member_is_number(t))
      return true;
   nir_deref_instr *to = c->ret_fields[(*at)++];
   if (!given)
      return true;
   if (v->kind != AIR_VAL_SSA)
      return air_error(c, "instruction: number %u of a returned struct is not a "
                          "number, from a function called in the module", *at - 1);
   nir_store_deref(&c->b, to, v->def, nir_component_mask(v->def->num_components));
   return true;
}

static bool
emit_return(struct air_ctx *c, const struct air_inst *in)
{
   if (in->num_operands == 0)
      return true;
   struct air_val *v = air_get(c, in->operands[0]);
   if (!v)
      return false;

   /* Inside a callee the return value goes through the out-parameter the
    * caller passed, because a NIR call has no destination. The entry point
    * has no such parameter and its return is its render targets, below.
    */
   if (c->num_ret_fields) {
      /* A callee returning a struct: one out-parameter per number in it
       * (ret_leaves), because a NIR parameter carries a number and a struct
       * here is a tree of values. A member the callee left out of its
       * insertvalue chain is undef -- Metal's own vertex-output structs leave
       * their padding field exactly that way, so this is the normal case and
       * not a defect.
       */
      unsigned at = 0;
      if (v->kind != AIR_VAL_AGG)
         return air_error(c, "instruction: a returned struct that was never built, "
                             "from a function called in the module");
      return store_returned(c, v, c->fn->fn_type->elem, &at);
   }
   if (c->ret_deref) {
      nir_def *d = air_get_ssa(c, in->operands[0]);
      if (!d)
         return air_error(c, "instruction: a return of a value this cannot put in a "
                             "register, from a function called in the module");
      nir_store_deref(&c->b, c->ret_deref, d, nir_component_mask(d->num_components));
      return true;
   }

   const struct air_type *rt = in->operands[0]->type;
   if (rt->kind == AIR_TYPE_STRUCT) {
      if (v->kind != AIR_VAL_AGG || v->num_elems != rt->num_members)
         return air_error(c, "instruction: a returned struct that was never built");
      for (unsigned i = 0; i < v->num_elems; i++) {
         if (!c->outputs[i].var)
            return air_error(c, "interface: field %u of the result has no output", i);
         if (v->elems[i] && c->outputs[i].location == VARYING_SLOT_CLIP_DIST0) {
            /* beyond2lte: the array's floats, and zero for the planes it does not have */
            const struct air_val *e = v->elems[i];
            nir_def *d[4];
            for (unsigned k = 0; k < 4; k++) {
               const struct air_val *f = e->kind == AIR_VAL_AGG ? (k < e->num_elems ? e->elems[k] : NULL) : k ? NULL : e;
               d[k] = f && f->kind == AIR_VAL_SSA ? f->def : nir_imm_float(&c->b, 0.0f);
            }
            nir_store_var(&c->b, c->outputs[i].var, nir_vec(&c->b, d, 4), 0xf);
            continue;
         }
         if (!v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA)
            continue; /* a field left undef is a target nothing writes */
         nir_store_var(&c->b, c->outputs[i].var, v->elems[i]->def,
                       BITFIELD_MASK(v->elems[i]->def->num_components));
      }
      return true;
   }
   if (v->kind != AIR_VAL_SSA)
      return air_error(c, "instruction: a returned value that is not a number");
   if (!c->num_outputs || !c->outputs[0].var)
      return air_error(c, "interface: a returned value with no output");
   nir_store_var(&c->b, c->outputs[0].var, v->def, BITFIELD_MASK(v->def->num_components));
   return true;
}

/* The blocks in reverse post-order, so that every value is translated before
 * it is used: LLVM lays blocks out in its own order, and a block whose only
 * predecessor comes after it in that order is ordinary (a loop's exit, say).
 * Reverse post-order respects dominance, which is exactly the guarantee the
 * translation needs. Blocks the entry cannot reach are left out, and the phi
 * pass below ignores edges from them.
 */
static unsigned
reverse_post_order(struct air_ctx *c, const struct air_function *f, unsigned *order)
{
   unsigned n = f->num_blocks;
   uint8_t *state = rzalloc_array(c->mem_ctx, uint8_t, MAX2(n, 1)); /* 0 new, 1 open, 2 done */
   unsigned *stack = rzalloc_array(c->mem_ctx, unsigned, MAX2(n, 1));
   unsigned *next_succ = rzalloc_array(c->mem_ctx, unsigned, MAX2(n, 1));
   unsigned sp = 0, num_post = 0;

   stack[sp++] = 0;
   state[0] = 1;
   while (sp) {
      unsigned bi = stack[sp - 1];
      const struct air_block *blk = &f->blocks[bi];
      const struct air_inst *term = blk->insts[blk->num_insts - 1];
      if (next_succ[bi] < term->num_targets) {
         unsigned to = term->targets[next_succ[bi]++]->index;
         if (state[to] == 0) {
            state[to] = 1;
            next_succ[to] = 0;
            stack[sp++] = to;
         }
         continue;
      }
      state[bi] = 2;
      order[num_post++] = bi; /* post-order */
      sp--;
   }
   /* reverse it in place */
   for (unsigned i = 0; i < num_post / 2; i++) {
      unsigned t = order[i];
      order[i] = order[num_post - 1 - i];
      order[num_post - 1 - i] = t;
   }
   return num_post;
}

static bool translate_body(struct air_ctx *c);
static void materialise_globals(struct air_ctx *c);

/* Does this value hold a pointer anywhere inside it? */
static bool
val_holds_ptr(const struct air_val *v)
{
   if (!v)
      return false;
   if (val_is_pointerish(v))
      return true;
   if (v->kind != AIR_VAL_AGG)
      return false;
   for (unsigned i = 0; i < v->num_elems; i++)
      if (val_holds_ptr(v->elems[i]))
         return true;
   return false;
}

/* A function of the module, translated as a nir_function so that
 * nir_inline_functions can fold it into its callers afterwards.
 *
 * Translating it in place at the call site was the other option and is worse:
 * the callees here are not straight-line code -- FilmGrainLuma has 17 blocks
 * and 24 branches -- so inlining by hand would mean reproducing a CFG inside
 * another one, with its own block map and phis. NIR already has that pass.
 *
 * The return goes through an out-parameter at index 0, with is_return set,
 * because a NIR call has no destination; this is the convention spirv_to_nir
 * uses (vtn_cfg.c) and the one nir_inline_functions expects.
 *
 * The per-function tables are swapped rather than shared: values, blocks and
 * phis are all keyed on this function's own objects, and leaving the caller's
 * entries in place would let a callee resolve a value it cannot see.
 */
/* B2L (B1L-0084): the numeric leaves of an aggregate, depth first; ~0u if one is not a number */
static unsigned
b2l_leaves(const struct air_val *v, nir_def **out, unsigned n)
{
   if (!v || v->kind == AIR_VAL_NONE)
      return n;
   if (v->kind == AIR_VAL_SSA) {
      if (out)
         out[n] = v->def;
      return n + 1;
   }
   if (v->kind != AIR_VAL_AGG)
      return ~0u;
   for (unsigned k = 0; k < v->num_elems && n != ~0u; k++)
      n = b2l_leaves(v->elems[k], out, n);
   return n;
}

/* the same aggregate in the callee, its leaves the parameters from *pidx on */
static struct air_val *
b2l_rebuild(struct air_ctx *c, const struct air_val *v, unsigned *pidx)
{
   if (!v || v->kind == AIR_VAL_NONE)
      return (struct air_val *)v;
   if (v->kind == AIR_VAL_SSA)
      return air_val_ssa(c, nir_load_param(&c->b, (*pidx)++));
   struct air_val *r = air_val_agg(c, v->num_elems);
   for (unsigned k = 0; k < v->num_elems; k++)
      r->elems[k] = b2l_rebuild(c, v->elems[k], pidx);
   return r;
}

/* B2L (B1L-0084): a value with nothing in it: undef, or an aggregate of such */
static bool
b2l_val_empty(const struct air_val *v)
{
   if (!v || v->kind == AIR_VAL_NONE)
      return true;
   if (v->kind == AIR_VAL_SSA)
      return v->def && v->def->parent_instr->type == nir_instr_type_undef;
   if (v->kind == AIR_VAL_AGG) {
      for (unsigned k = 0; k < v->num_elems; k++)
         if (!b2l_val_empty(v->elems[k]))
            return false;
      return true;
   }
   return false;
}

/* B2L (B1L-0084): a resolved pointer whose offset is none or a constant, so the callee can have its own copy */
static bool
b2l_ptr_fixed(const struct air_val *v)
{
   return v && v->kind == AIR_VAL_PTR && (!v->ptr.offset || nir_src_is_const(nir_src_for_ssa(v->ptr.offset)));
}

static struct air_val *
b2l_ptr_here(struct air_ctx *c, struct air_val *v)
{
   if (!v->ptr.offset)
      return v;
   struct air_ptr p = v->ptr;
   p.offset = nir_imm_int(&c->b, (int)nir_src_as_uint(nir_src_for_ssa(v->ptr.offset)));
   return air_val_ptr(c, p);
}

/* beyond2lte: a pointer chosen at run time as an argument, however deep the choice: for
 * each choice its condition, then its two sides; for each pointer its offset. The three
 * walks below keep one order.
 */
static unsigned
choice_params(const struct air_val *v)
{
   if (v && v->kind == AIR_VAL_PTR)
      return 1;
   if (!v || v->kind != AIR_VAL_PTR_SELECT || v->num_elems != 2)
      return ~0u;
   unsigned x = choice_params(v->elems[0]), y = choice_params(v->elems[1]);
   return x == ~0u || y == ~0u ? ~0u : 1 + x + y;
}

/* in the caller: the values */
static void
choice_pass(struct air_ctx *c, const struct air_val *v, nir_call_instr *call, unsigned *idx)
{
   if (v->kind == AIR_VAL_PTR) {
      nir_def *off = v->ptr.offset;
      call->params[(*idx)++] = nir_src_for_ssa(off ? nir_u2u32(&c->b, off) : nir_imm_int(&c->b, 0));
      return;
   }
   call->params[(*idx)++] = nir_src_for_ssa(nir_b2i32(&c->b, v->def));
   choice_pass(c, v->elems[0], call, idx);
   choice_pass(c, v->elems[1], call, idx);
}

/* in the callee: the same choice, made of its parameters */
static struct air_val *
choice_param(struct air_ctx *c, const struct air_val *v, unsigned *pidx)
{
   if (v->kind == AIR_VAL_PTR) {
      struct air_ptr p = v->ptr;
      nir_def *off = nir_load_param(&c->b, (*pidx)++);
      if (p.offset)
         p.offset = off;
      return air_val_ptr(c, p);
   }
   nir_def *cond = nir_ine_imm(&c->b, nir_load_param(&c->b, (*pidx)++), 0);
   struct air_val *x = choice_param(c, v->elems[0], pidx);
   struct air_val *y = choice_param(c, v->elems[1], pidx);
   return air_val_ptr_select(c, cond, x, y);
}

static nir_function *
translate_callee(struct air_ctx *c, const struct air_function *f,
                 struct air_val **argv, bool *is_param)
{
   /* A texture, sampler or buffer argument is not a value in this frontend: it
    * is resolved at translation time into a binding, and tex_handle wants an
    * AIR_VAL_PTR rather than an SSA def. Such an argument is bound from the
    * caller's own resolution and takes no NIR parameter, which specialises the
    * callee to its call site -- so it is not cached. Each of the four modules
    * that needs this has exactly one call site, counted beforehand.
    *
    * A pointer carrying a byte offset is refused instead: that offset is an
    * nir_def of the CALLER's impl, and using it here would be the same
    * cross-function def/use that the globals used to cause.
    */
   bool specialised = false;
   unsigned b2l_extra = 0;   /* B2L (B1L-0084): the leaves of aggregate arguments */
   for (unsigned i = 0; i < f->num_args; i++) {
      /* A struct holding a pointer counts as one too: CoreImage passes a
       * texture and a sampler as metal::texture2d and metal::sampler, which
       * are one-field structs wrapping the address-space-1 and -2 pointers.
       * Passing such a struct as a NIR value would hand the callee something
       * it then takes extractvalue of, and extractvalue of a value that is not
       * an aggregate here is exactly the error this used to produce.
       */
      /* B2L (B1L-0084): a choice between a pointer and null passes the pointer */
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT && argv[i]->num_elems == 2) {
         struct air_val *x = argv[i]->elems[0], *y = argv[i]->elems[1];
         if (x && x->kind == AIR_VAL_PTR && x->ptr.class == AIR_PTR_NONE && y && y->kind == AIR_VAL_PTR)
            argv[i] = y;
         else if (y && y->kind == AIR_VAL_PTR && y->ptr.class == AIR_PTR_NONE && x && x->kind == AIR_VAL_PTR)
            argv[i] = x;
      }
      {   /* B2L (B1L-0084): an aggregate argument holding nothing takes no parameter */
         const struct air_type *at0 = f->args[i].type;
         if (argv && at0 && (at0->kind == AIR_TYPE_ARRAY || at0->kind == AIR_TYPE_STRUCT) &&
             b2l_val_empty(argv[i])) {
            is_param[i] = false;
            specialised = true;
            continue;
         }
         unsigned nl;
         if (argv && argv[i] && argv[i]->kind == AIR_VAL_AGG && at0 &&
             (at0->kind == AIR_TYPE_ARRAY || at0->kind == AIR_TYPE_STRUCT) &&
             (nl = b2l_leaves(argv[i], NULL, 0)) != ~0u) {
            is_param[i] = true;
            specialised = true;
            b2l_extra += nl;
            continue;
         }
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT &&
          choice_params(argv[i]) != ~0u) {   /* B2L_SELECT_ARG (B1L-0084) */
         is_param[i] = true;
         specialised = true;
         b2l_extra += choice_params(argv[i]);
         continue;
      }
      bool ptr = argv && argv[i] && (argv[i]->kind == AIR_VAL_PTR ||
                                     val_holds_ptr(argv[i]));
      /* B2L (B1L-0083): a pointer at a computed offset passes that offset as a parameter */
      if (ptr && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset) {
         /* beyond2lte: and one at a constant offset the constant, so that a local struct the callee gets
          * by address is still known there with the pointers in it (VFX's particle_data) */
         is_param[i] = !nir_src_is_const(nir_src_for_ssa(argv[i]->ptr.offset));
         specialised = true;
         continue;
      }
      /* The same reason, for the two pointers that are values: a chosen
       * pointer's condition is a def of the CALLER's impl, and a slot's
       * soundness rests on every use being in one block of one function.
       */
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT) {
         air_error(c, "intrinsic: a call passing a pointer chosen at run time as "
                      "argument %u", i);
         return NULL;
      }
      is_param[i] = !ptr;
      specialised |= ptr;
   }

   struct hash_entry *e = specialised ? NULL : _mesa_hash_table_search(c->fns, f);
   if (e)
      return e->data;

   if (f->is_declaration || !f->num_blocks) {
      air_error(c, "intrinsic: a call of %s, which the module only declares",
                f->base.name ? f->base.name : "a function");
      return NULL;
   }

   const struct air_type *rt = f->fn_type->elem;   /* FUNCTION: the return type */
   bool has_ret = rt && rt->kind != AIR_TYPE_VOID;
   /* A struct return takes one out-parameter per member rather than one for the
    * whole value. Four of QuartzCore's vertex shaders are nothing but a wrapper
    * around such a function -- `tail call fastcc`, then extractvalue of each
    * field -- and before this they stopped at the call with "an aggregate where
    * a number belongs", which was emit_return inside the callee asking for the
    * returned struct as a register.
    */
   bool ret_struct = has_ret && (rt->kind == AIR_TYPE_STRUCT || rt->kind == AIR_TYPE_ARRAY);
   unsigned nret = ret_struct ? ret_leaves(rt, NULL, 0) : has_ret;
   const struct air_type **ret_types = rzalloc_array(c->mem_ctx, const struct air_type *, MAX2(nret, 1));
   if (ret_struct)
      ret_leaves(rt, ret_types, 0);
   unsigned nparams = 3 * f->num_args + nret + b2l_extra;   /* B2L (B1L-0084): a chosen pointer takes three */
   nir_function *fn = nir_function_create(c->nir, f->base.name ? f->base.name : "callee");
   fn->num_params = nparams;
   fn->params = rzalloc_array(c->nir, nir_parameter, MAX2(nparams, 1));
   fn->should_inline = true;

   unsigned idx = 0;
   const struct glsl_type *ret_glsl = NULL;
   if (ret_struct) {
      for (unsigned i = 0; i < nret; i++) {
         fn->params[idx++] = (nir_parameter){
            .num_components = 1, .bit_size = 32,
            .is_return = true,
            .mode = nir_var_function_temp,
            .type = param_glsl_type(c, ret_types[i]),
         };
      }
   } else if (has_ret) {
      ret_glsl = param_glsl_type(c, rt);
      fn->params[idx++] = (nir_parameter){
         .num_components = 1, .bit_size = 32,
         .is_return = true,
         .mode = nir_var_function_temp,
         .type = ret_glsl,
      };
   }
   for (unsigned i = 0; i < f->num_args; i++) {
      if (!is_param[i])
         continue;
      const struct air_type *at = f->args[i].type;
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_AGG) {   /* B2L (B1L-0084): one parameter a leaf */
         nir_def *lv[256];
         unsigned nl = b2l_leaves(argv[i], NULL, 0);
         if (nl > 256) {
            air_error(c, "intrinsic: an aggregate argument of %u leaves", nl);
            return NULL;
         }
         b2l_leaves(argv[i], lv, 0);
         for (unsigned q = 0; q < nl; q++)
            fn->params[idx++] = (nir_parameter){ .num_components = (uint8_t)lv[q]->num_components,
                                                 .bit_size = (uint8_t)lv[q]->bit_size };
         continue;
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT) {   /* B2L (B1L-0084): conditions and offsets */
         for (unsigned q = 0, np = choice_params(argv[i]); q < np; q++)
            fn->params[idx++] = (nir_parameter){ .num_components = 1, .bit_size = 32 };
         continue;
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset) {
         fn->params[idx++] = (nir_parameter){ .num_components = 1, .bit_size = 32 };   /* B2L (B1L-0083) */
         continue;
      }
      fn->params[idx++] = (nir_parameter){
         .num_components = (uint8_t)air_nir_components(at),
         .bit_size = (uint8_t)air_nir_bit_size(c, at),
      };
   }
   fn->num_params = idx;   /* the pointers took no parameter */

   /* cached before the body is translated, so that a callee which calls itself
    * meets its own declaration rather than being translated for ever */
   if (!specialised)
      _mesa_hash_table_insert(c->fns, f, fn);
   else
      _mesa_hash_table_insert(c->fns, fn, fn);

   nir_builder saved_b = c->b;
   const struct air_function *saved_fn = c->fn;
   struct hash_table *sv = c->values, *sb = c->blocks,
                     *sp = c->phi_cursors, *sr = c->phi_regs;
   nir_deref_instr *saved_ret = c->ret_deref;
   nir_deref_instr **saved_ret_fields = c->ret_fields;
   unsigned saved_num_ret_fields = c->num_ret_fields;
   /* a constant of the caller is a def of the caller's impl, so the place
    * constants are built belongs to the function being translated, like the
    * values table above */
   nir_cursor saved_consts = c->const_cursor;

   c->fn = f;
   c->values = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->blocks = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->phi_cursors = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->phi_regs = _mesa_pointer_hash_table_create(c->mem_ctx);
   c->b = nir_builder_at(nir_before_impl(nir_function_impl_create(fn)));
   /* as for the entry point: this translator emits an unstructured CFG with
    * nir_goto, and nir_goto_if asserts on a structured impl. A new impl is
    * structured by default, so a callee crashed on its first branch -- which
    * is what the corpus's reader count caught, 456 falling to 454. */
   c->b.impl->structured = false;
   c->const_cursor = nir_before_impl(c->b.impl);
   c->ret_deref = NULL;
   c->ret_fields = NULL;
   c->num_ret_fields = 0;

   /* this function's own globals, built in its own builder */
   materialise_globals(c);

   bool ok = true;
   /* The caller passes each deref's own def and the callee casts it back, which
    * is the convention nir_functions.c documents: load_param is replaced by the
    * call's source at inline time and nir_opt_deref removes the cast afterwards.
    */
   if (ret_struct) {
      c->ret_fields = rzalloc_array(c->mem_ctx, nir_deref_instr *, MAX2(nret, 1));
      c->num_ret_fields = MAX2(nret, 1);
      for (unsigned i = 0; i < nret; i++)
         c->ret_fields[i] =
            nir_build_deref_cast(&c->b, nir_load_param(&c->b, i),
                                 nir_var_function_temp,
                                 param_glsl_type(c, ret_types[i]), 0);
   } else if (has_ret) {
      c->ret_deref = nir_build_deref_cast(&c->b, nir_load_param(&c->b, 0),
                                          nir_var_function_temp, ret_glsl, 0);
   }
   unsigned pidx = nret;
   for (unsigned i = 0; i < f->num_args && ok; i++) {
      if (!is_param[i]) {
         struct air_val *v = argv[i];   /* the caller's own resolution */
         if (v && v->kind == AIR_VAL_PTR && !(v = ptr_for_this_impl(c, v))) {
            ok = air_error(c, "intrinsic: a call passing a pointer at an offset only the caller knows");
            continue;
         }
         air_set(c, &f->args[i], v);
         continue;
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_AGG) {   /* B2L (B1L-0084): the aggregate, rebuilt */
         air_set(c, &f->args[i], b2l_rebuild(c, argv[i], &pidx));
         continue;
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT) {   /* B2L (B1L-0084): the condition is a parameter */
         air_set(c, &f->args[i], choice_param(c, argv[i], &pidx));
         continue;
      }
      if (argv && argv[i] && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset) {
         struct air_ptr p = argv[i]->ptr;   /* B2L (B1L-0083): the caller's resolution, its offset a parameter */
         p.offset = nir_load_param(&c->b, pidx++);
         air_set(c, &f->args[i], air_val_ptr(c, p));
         continue;
      }
      air_set(c, &f->args[i], air_val_ssa(c, nir_load_param(&c->b, pidx++)));
   }
   if (ok)
      ok = translate_body(c);

   c->b = saved_b;
   c->fn = saved_fn;
   c->values = sv;
   c->blocks = sb;
   c->phi_cursors = sp;
   c->phi_regs = sr;
   c->const_cursor = saved_consts;
   c->ret_deref = saved_ret;
   c->ret_fields = saved_ret_fields;
   c->num_ret_fields = saved_num_ret_fields;
   return ok ? fn : NULL;
}

/* beyond2lte: a function that returns a struct with a pointer in it. Such a value is this
 * frontend's own resolution of a binding and not a number, so no NIR parameter can bring it
 * back from a nir_function. Core Image's stitched kernels do this for every `sampler` they
 * take (_ci_sampler_builder: a texture, a sampler, a transform and a place, put into one
 * struct). Those builders are one block with no branch, so the block is translated where
 * it is called, on the caller's own values, and there is no CFG to put inside another.
 */
static bool
returns_pointer_struct(const struct air_function *f)
{
   const struct air_type *rt = f->fn_type->elem;

   if (f->is_declaration || f->num_blocks != 1 || !rt || rt->kind != AIR_TYPE_STRUCT)
      return false;
   for (unsigned i = 0; i < rt->num_members; i++) {
      const struct air_type *m = rt->members[i];
      while (m->kind == AIR_TYPE_STRUCT && m->num_members == 1)   /* metal::texture2d */
         m = m->members[0];
      if (m->kind == AIR_TYPE_POINTER)
         return true;
   }
   return false;
}

static bool
call_in_place(struct air_ctx *c, const struct air_inst *in, const struct air_function *f,
              struct air_val **argv)
{
   const struct air_block *blk = &f->blocks[0];
   const struct air_function *saved_fn = c->fn;
   struct air_val *result = NULL;
   bool ok = true;

   if (c->in_place_depth >= 32)
      return air_error(c, "intrinsic: calls of straight-line functions nested past 32");
   c->in_place_depth++;
   c->fn = f;
   for (unsigned i = 0; i < f->num_args; i++)
      air_set(c, &f->args[i], argv[i]);
   for (unsigned i = 0; i < blk->num_insts && ok; i++) {
      const struct air_inst *k = blk->insts[i];
      if (k->op == AIR_OP_RET) {
         result = k->num_operands ? air_get(c, k->operands[0]) : NULL;
         break;
      }
      ok = translate_instruction(c, k);
   }
   c->fn = saved_fn;
   c->in_place_depth--;
   if (!ok)
      return false;
   if (!result)
      return air_error(c, "intrinsic: a straight-line function that returns nothing to read");
   air_set(c, &in->base, result);
   return true;
}

/* beyond2lte: one local variable for each number of a result, in the order of ret_leaves */
static nir_variable **
returned_variables(struct air_ctx *c, const struct air_type *rt)
{
   unsigned n = ret_leaves(rt, NULL, 0);
   const struct air_type **types = rzalloc_array(c->mem_ctx, const struct air_type *, MAX2(n, 1));
   nir_variable **vars = rzalloc_array(c->mem_ctx, nir_variable *, MAX2(n, 1));
   ret_leaves(rt, types, 0);
   for (unsigned i = 0; i < n; i++)
      vars[i] = nir_local_variable_create(c->b.impl, param_glsl_type(c, types[i]), "callret");
   return vars;
}

/* the result, read back out of them; what is not a number stays without a value */
static struct air_val *
load_returned(struct air_ctx *c, const struct air_type *t, nir_variable **vars, unsigned *at)
{
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      struct air_val *v = air_val_agg(c, n);
      for (unsigned i = 0; i < n; i++)
         v->elems[i] = load_returned(c, t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem, vars, at);
      return v;
   }
   return ret_member_is_number(t) ? air_val_ssa(c, nir_load_var(&c->b, vars[(*at)++])) : NULL;
}

/* A call of one function, its results into `ret` when the caller gives the variables, or into the instruction */
static bool
call_function(struct air_ctx *c, const struct air_inst *in, const struct air_function *f, nir_variable **ret)
{
   const char *name = f->base.name ? f->base.name : "a function";

   if (in->num_operands - 1 != f->num_args)
      return air_error(c, "intrinsic: a call of %s with %u arguments, wanting %u", name,
                       in->num_operands - 1, f->num_args);

   /* resolved in the CALLER's value map, which is the live one here */
   struct air_val **argv = rzalloc_array(c->mem_ctx, struct air_val *,
                                         MAX2(f->num_args, 1));
   bool *is_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));
   for (unsigned i = 0; i < f->num_args; i++) {
      argv[i] = air_get(c, in->operands[i + 1]);
      if (!argv[i])
         return false;
   }

   if (returns_pointer_struct(f))
      return ret ? air_error(c, "intrinsic: a call through a pointer of %s, which returns a pointer", name)
                 : call_in_place(c, in, f, argv);

   const struct air_type *rt = f->fn_type->elem;   /* FUNCTION: the return type */
   if (c->options && c->options->layout_only && f->is_declaration) {   /* beyond2lte: see nir_air.h */
      unsigned at = 0;
      if (!ret && rt->kind != AIR_TYPE_VOID)
         air_set(c, &in->base, load_returned(c, rt, returned_variables(c, rt), &at));
      return true;
   }

   nir_function *fn = translate_callee(c, f, argv, is_param);
   if (!fn)
      return false;   /* translate_callee has said why */

   /* one local per number of the result, in the order translate_callee made its parameters from */
   bool own = !ret;
   if (own)
      ret = returned_variables(c, rt);
   nir_call_instr *call = nir_call_instr_create(c->nir, fn);
   unsigned idx = 0;
   for (unsigned i = 0, n = ret_leaves(rt, NULL, 0); i < n; i++)
      call->params[idx++] = nir_src_for_ssa(&nir_build_deref_var(&c->b, ret[i])->def);
   /* operand 0 is the callee; the arguments follow it */
   for (unsigned i = 0; i < f->num_args; i++) {
      if (!is_param[i])
         continue;
      if (argv[i] && argv[i]->kind == AIR_VAL_AGG) {   /* B2L (B1L-0084): the aggregate's leaves */
         nir_def *lv[256];
         unsigned nl = b2l_leaves(argv[i], lv, 0);
         for (unsigned q = 0; q < nl; q++)
            call->params[idx++] = nir_src_for_ssa(lv[q]);
         continue;
      }
      if (argv[i] && argv[i]->kind == AIR_VAL_PTR_SELECT) {   /* B2L (B1L-0084): conditions and offsets */
         choice_pass(c, argv[i], call, &idx);
         continue;
      }
      if (argv[i] && argv[i]->kind == AIR_VAL_PTR && argv[i]->ptr.offset) {
         call->params[idx++] = nir_src_for_ssa(argv[i]->ptr.offset);   /* B2L (B1L-0083) */
         continue;
      }
      nir_def *a = air_get_ssa(c, in->operands[i + 1]);
      if (!a)
         return air_error(c, "intrinsic: argument %u of %s is not a value this can pass",
                          i, name);
      call->params[idx++] = nir_src_for_ssa(a);
   }
   nir_builder_instr_insert(&c->b, &call->instr);

   if (own && rt->kind != AIR_TYPE_VOID) {
      unsigned at = 0;
      air_set(c, &in->base, load_returned(c, rt, ret, &at));
   }
   return true;
}

/* beyond2lte: which functions have their address in a value: an operand other than the callee of a call, or part of a
 * constant */
static void
note_address(struct air_ctx *c, const struct air_value *v, unsigned depth)
{
   if (!v || depth > 8)
      return;
   if (v->kind == AIR_VALUE_FUNCTION) {
      uint32_t n = function_number(c->m, v);
      if (n)
         c->address_taken[n - 1] = true;
      return;
   }
   const struct air_constant *k = air_value_as_constant(v);
   if (!k)
      return;
   if (k->ckind == AIR_CONST_AGGREGATE)
      for (unsigned i = 0; i < k->num_elems; i++)
         note_address(c, k->elems[i], depth + 1);
   else if (k->ckind == AIR_CONST_EXPR)
      for (unsigned i = 0; i < k->num_operands; i++)
         note_address(c, k->operands[i], depth + 1);
}

static void
find_address_taken(struct air_ctx *c)
{
   c->address_taken = rzalloc_array(c->mem_ctx, bool, MAX2(c->m->num_functions, 1));
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      const char *name = c->m->globals[i]->base.name;
      if (!name || strncmp(name, "llvm.", 5))
         note_address(c, c->m->globals[i]->init, 0);
   }
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const struct air_function *f = c->m->functions[i];
      for (unsigned b = 0; b < f->num_blocks; b++)
         for (unsigned k = 0; k < f->blocks[b].num_insts; k++) {
            const struct air_inst *in = f->blocks[b].insts[k];
            for (unsigned o = in->op == AIR_OP_CALL; o < in->num_operands; o++)
               note_address(c, in->operands[o], 0);
         }
   }
}

static nir_block *
new_block(struct air_ctx *c)
{
   nir_block *n = nir_block_create(c->nir);
   exec_list_push_tail(&c->b.impl->body, &n->cf_node.node);
   n->cf_node.parent = &c->b.impl->cf_node;
   return n;
}

/* A call of a function this module defines. The callee is translated as a
 * nir_function (above) and the call becomes a nir_call, which
 * nir_inline_functions folds in after the whole shader is translated.
 *
 * This used to be refused outright, with a comment saying no system shader
 * needed it because Apple's own inliner had already flattened every one. That
 * was not true: six entry points of the corpus call a function in their module
 * and five of them are compute kernels, which is how the claim went unnoticed
 * -- nothing dispatched a kernel until there was something to dispatch it with.
 */
bool
air_call_in_module(struct air_ctx *c, const struct air_inst *in, const char *name)
{
   const struct air_function *f = NULL;
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const char *fname = c->m->functions[i]->base.name;
      if (fname && !strcmp(fname, name)) {
         f = c->m->functions[i];
         break;
      }
   }
   /* B2L (B1L-0234): a visible function's reference is a call of the function a linked module defines */
   static const char b2l_ref[] = ".MTL_VISIBLE_FN_REF";
   size_t b2l_nl = strlen(name), b2l_rl = sizeof(b2l_ref) - 1;
   if (f && f->is_declaration && b2l_nl > b2l_rl && !strcmp(name + b2l_nl - b2l_rl, b2l_ref)) {
      for (unsigned i = 0; i < c->m->num_functions; i++) {
         const char *fname = c->m->functions[i]->base.name;
         if (fname && strlen(fname) == b2l_nl - b2l_rl && !strncmp(fname, name, b2l_nl - b2l_rl) &&
             !c->m->functions[i]->is_declaration && c->m->functions[i]->num_blocks) {
            f = c->m->functions[i];
            break;
         }
      }
   }
   if (!f)
      return air_error(c, "intrinsic: a call of %s, which is not a function of this "
                          "module", name);

   return call_function(c, in, f, NULL);
}

/* beyond2lte: a call through a pointer. A function's address is its number in the module, so the functions it can be
 * are those of the call's type whose address the module takes anywhere; each is called on its own branch and all of
 * them return into the same variables. The impl is still unstructured here, like the chain a switch becomes.
 */
static bool
translate_indirect_call(struct air_ctx *c, const struct air_inst *in)
{
   nir_def *which = air_get_ssa(c, in->operands[0]);
   if (!which)
      return false;
   if (!c->address_taken)
      find_address_taken(c);

   const struct air_function **can = rzalloc_array(c->mem_ctx, const struct air_function *, MAX2(c->m->num_functions, 1));
   unsigned n = 0;
   for (unsigned i = 0; i < c->m->num_functions; i++)
      if (c->address_taken[i] && c->m->functions[i]->fn_type == in->aux_type)
         can[n++] = c->m->functions[i];
   if (!n)
      return air_error(c, "instruction: a call through a pointer to no function of this module");

   const struct air_type *rt = in->aux_type->elem;
   nir_variable **ret = returned_variables(c, rt);
   nir_block *after = new_block(c);
   for (unsigned i = 0; i < n; i++) {
      nir_block *next = NULL;
      if (i + 1 < n) {
         nir_block *here = new_block(c);
         next = new_block(c);
         nir_goto_if(&c->b, here, nir_ieq_imm(&c->b, which, function_number(c->m, &can[i]->base)), next);
         c->b.cursor = nir_after_block(here);
      }
      if (!call_function(c, in, can[i], ret))
         return false;
      nir_goto(&c->b, after);
      if (next)
         c->b.cursor = nir_after_block(next);
   }
   c->b.cursor = nir_after_block(after);
   if (rt->kind != AIR_TYPE_VOID) {
      unsigned at = 0;
      air_set(c, &in->base, load_returned(c, rt, ret, &at));
   }
   return true;
}

/* The air.visible_input node for argument i, or NULL. The nodes carry a
 * parameter number as their first operand rather than being in order, so they
 * are searched by it.
 */
static const struct air_md *
arg_md(const struct air_md *inputs, unsigned i)
{
   for (unsigned k = 0; k < (inputs ? inputs->num_ops : 0); k++) {
      const struct air_md *n = inputs->ops[k];
      uint64_t which;
      if (n && md_int(n, 0, &which) && which == i)
         return n;
   }
   return NULL;
}

/* An air.visible library function, inside an entry point we generate for it.
 *
 * A library function is not a shader. Metal links one into a caller at
 * pipeline time through the ABI its own metadata describes -- air.stitching_info
 * names the four functions that do it (load_argument, copy_from_buffer,
 * store_return_value, destroy) and gives each argument's size and alignment --
 * and none of that is implemented here: it belongs to the runtime, not to the
 * compiler. So 135 modules of the corpus, a third of it, had nothing that
 * could be dispatched and were counted only as refused.
 *
 * This wraps one instead: argument i is read from device buffer 0 at byte
 * 16*i, the function is called, and the return value is written to device
 * buffer 1 at offset 0, by a single thread. The 16-byte slot is Apple's own
 * size and alignment for a float4 (the air.vector_type node beside each
 * stitching argument says 16 and 16), and a fixed slot makes the layout
 * derivable from the signature alone -- which is what lets a harness on this
 * machine fill the same bytes and compare the result.
 *
 * What that measures is the body: its arithmetic, its control flow, its calls.
 * What it does not touch is the stitching ABI, so a wrapped function is
 * reported in a row of its own and never counted among the corpus's entry
 * points.
 */
static bool
wrap_library_function(struct air_ctx *c, const struct air_md *out_md,
                      const struct air_md *in_md)
{
   const struct air_function *f = c->fn;

   /* The result buffer carries the function's own air.arg_type_name ("float4"
    * and the like, from air.visible_output): a harness that fills the argument
    * buffer has to know how to read the bytes that come back, and Apple's name
    * for the type is a better source for that than our reading of the LLVM
    * type -- the two can then be checked against each other.
    */
   add_resource(c, AIR_RESOURCE_DEVICE_BUFFER, 0, 16 * MAX2(f->num_args, 1),
                true, false, ~0u, NULL);
   add_resource(c, AIR_RESOURCE_DEVICE_BUFFER, 1, 16, false, true, ~0u, out_md);

   struct air_val **argv = rzalloc_array(c->mem_ctx, struct air_val *,
                                         MAX2(f->num_args, 1));
   bool *is_param = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_args, 1));

   /* Eleven of the corpus's library functions are CoreImage's sampling helpers,
    * and they take what CoreImage hands a stitched function: a texture, a
    * sampler and a transform. Apple passes the first two as one-field structs
    * named metal::texture2d and metal::sampler -- the field being exactly the
    * address-space-1 or -2 pointer an entry point's texture or sampler
    * argument is -- and the transform as a bare constant-space pointer. Those
    * three shapes are bound rather than loaded: a texture is not a value in
    * this frontend (section 7.4), so the wrapper resolves each to a binding
    * and the harness binds its own texture, sampler and constant buffer there.
    *
    * Keyed on the struct's name, which is Apple's and is in these modules, and
    * not on "a struct with one pointer in it": the second would quietly accept
    * anything shaped alike.
    */
   unsigned next_tex = 0, next_samp = 0, next_ubo = 0;
   for (unsigned i = 0; i < f->num_args; i++) {
      const struct air_type *t = f->args[i].type;
      const char *sname = t->kind == AIR_TYPE_STRUCT ? t->name : NULL;
      bool is_tex = sname && !strncmp(sname, "struct.metal::texture", 21);
      bool is_samp = sname && !strcmp(sname, "struct.metal::sampler");

      if (is_tex || is_samp) {
         if (t->num_members != 1)
            return air_error(c, "library: %s has %u members, not the one pointer this "
                                "expects", sname, t->num_members);
         struct air_ptr p = {
            .class = is_tex ? AIR_PTR_TEXTURE : AIR_PTR_SAMPLER,
            .binding = is_tex ? next_tex : next_samp,
         };
         add_resource(c, is_tex ? AIR_RESOURCE_TEXTURE : AIR_RESOURCE_SAMPLER,
                      p.binding, 0, true, false, i, arg_md(in_md, i));
         if (is_tex)
            next_tex++;
         else
            next_samp++;
         /* the value is the struct, so the pointer goes inside an aggregate of
          * one: the body reaches it with extractvalue
          */
         struct air_val *agg = air_val_agg(c, 1);
         agg->elems[0] = air_val_ptr(c, p);
         argv[i] = agg;
         is_param[i] = false;
         continue;
      }

      if (t->kind == AIR_TYPE_POINTER && t->addrspace == 2) {
         /* the transform, as a constant buffer the harness fills */
         struct air_ptr p = { .class = AIR_PTR_UBO, .binding = next_ubo,
                              .pointee = t->elem };
         /* with the argument's own metadata, so the resource carries Apple's
          * name for it -- "float4x4" for the transform these functions take,
          * which is what lets the harness put something meaningful there
          * rather than the byte pattern
          */
         add_resource(c, AIR_RESOURCE_CONSTANT_BUFFER, next_ubo++, 256, true, false,
                      i, arg_md(in_md, i));
         argv[i] = air_val_ptr(c, p);
         is_param[i] = false;
         continue;
      }

      const struct air_type *e = t->kind == AIR_TYPE_VECTOR ? t->elem : t;
      bool numeric = e && (e->kind == AIR_TYPE_FLOAT || e->kind == AIR_TYPE_HALF ||
                           e->kind == AIR_TYPE_INT);
      if (!numeric || (t->kind != AIR_TYPE_VECTOR && t->kind != AIR_TYPE_FLOAT &&
                       t->kind != AIR_TYPE_HALF && t->kind != AIR_TYPE_INT))
         return air_error(c, "library: argument %u is none of a scalar, a vector, a "
                             "metal::texture, a metal::sampler or a constant pointer, "
                             "which is all this wrapper can supply", i);
      if (air_nir_components(t) * air_nir_bit_size(c, t) > 16 * 8)
         return air_error(c, "library: argument %u does not fit the wrapper's 16-byte "
                             "slot", i);

      struct air_ptr p = { .class = AIR_PTR_SSBO, .binding = 0, .pointee = t };
      nir_def *v = air_load_ptr(c, air_ptr_add(c, p, nir_imm_int(&c->b, 16 * i)), t, 16);
      if (!v)
         return false;
      argv[i] = air_val_ssa(c, v);
      is_param[i] = true;
   }

   const struct air_type *rt = f->fn_type->elem;
   const struct air_type *re = rt && rt->kind == AIR_TYPE_VECTOR ? rt->elem : rt;
   if (!rt || rt->kind == AIR_TYPE_VOID)
      return air_error(c, "library: the function returns nothing, so a wrapper would "
                          "have nothing to write");
   if (!re || (re->kind != AIR_TYPE_FLOAT && re->kind != AIR_TYPE_HALF &&
               re->kind != AIR_TYPE_INT))
      return air_error(c, "library: the return value is neither a scalar nor a vector");

   nir_function *fn = translate_callee(c, f, argv, is_param);
   if (!fn)
      return false;   /* translate_callee has said why */

   unsigned bits = air_nir_bit_size(c, rt);
   unsigned comps = air_nir_components(rt);
   const struct glsl_type *gt =
      glsl_vector_type(bits == 16 ? GLSL_TYPE_FLOAT16 :
                       bits == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_UINT, comps);
   nir_variable *tmp = nir_local_variable_create(c->b.impl, gt, "libret");

   nir_call_instr *call = nir_call_instr_create(c->nir, fn);
   unsigned idx = 0;
   call->params[idx++] = nir_src_for_ssa(&nir_build_deref_var(&c->b, tmp)->def);
   for (unsigned i = 0; i < f->num_args; i++) {
      /* only the arguments translate_callee made parameters: a texture, a
       * sampler or a constant pointer was bound into the callee instead, and
       * has no SSA def to pass. Passing one anyway inserts a call whose source
       * has no value, which NIR dereferences while adding uses -- a segfault
       * inside nir_instr_insert rather than a message.
       */
      if (!is_param[i])
         continue;
      nir_def *a = argv[i] ? argv[i]->def : NULL;
      if (!a)
         return air_error(c, "library: argument %u has no value to pass", i);
      call->params[idx++] = nir_src_for_ssa(a);
   }
   nir_builder_instr_insert(&c->b, &call->instr);

   struct air_ptr out = { .class = AIR_PTR_SSBO, .binding = 1, .pointee = rt };
   if (!air_store_ptr(c, out, nir_load_var(&c->b, tmp), 16))
      return false;

   /* the generated block ends the way a translated one does: this impl is
    * unstructured until nir_lower_goto_ifs runs over it
    */
   nir_goto(&c->b, c->b.impl->end_block);
   return true;
}

/* A phi of POINTERS, resolved rather than carried in a register.
 *
 * A pointer here is *(which resource, which byte offset)* decided while
 * translating, so it has no bits to put in a register and a phi of two of them
 * is not a value NIR can hold. It need not be: LLVM duplicates a
 * `getelementptr` onto two paths and phis the copies back, so both operands
 * name the same member -- 207 of the pointer phis in Resident Evil 4's library
 * are exactly that, and not one names two different members.
 *
 * Refused when they differ. This COULD go through the AIR_VAL_PTR_SELECT
 * machinery that already loads both sides and selects the values, but nothing
 * in reach needs it, a texture or a sampler is not a value that path can load,
 * and an untested path is worse than a refusal.
 *
 * `reachable` is why this is sound rather than optimistic: the blocks are
 * walked in reverse post order, so an operand coming in over a BACK edge has
 * not been translated yet. Skipping an operand merely because it is missing
 * would accept a loop-carried pointer by ignoring the edge that changes it, so
 * a missing operand from a reachable block is a refusal and only an edge the
 * entry cannot reach at all is passed over.
 */
/* B2L (B1L-0188): two pointers into one piece of byte-addressed memory, which differ by their offset alone */
static bool
b2l_ptr_same_memory(const struct air_ptr *a, const struct air_ptr *b)
{
   return a->class == b->class && a->binding == b->binding && a->is_image == b->is_image &&
          (a->class == AIR_PTR_UBO || a->class == AIR_PTR_SSBO || a->class == AIR_PTR_SHARED ||
           a->class == AIR_PTR_SCRATCH || a->class == AIR_PTR_CONSTANT_DATA);
}

/* B2L (B1L-0190): the first resolved pointer under a choice of pointers */
static const struct air_val *
b2l_ptr_leaf(const struct air_val *v)
{
   while (v && v->kind == AIR_VAL_PTR_SELECT && v->num_elems == 2)
      v = v->elems[0];
   return v && v->kind == AIR_VAL_PTR ? v : NULL;
}

/* B2L (B1L-0190): the byte offset of a pointer into `like`'s memory; a choice between two is a bcsel of theirs */
static nir_def *
b2l_ptr_offset(struct air_ctx *c, const struct air_val *v, const struct air_ptr *like)
{
   if (v && v->kind == AIR_VAL_PTR_SELECT && v->num_elems == 2) {
      nir_def *x = b2l_ptr_offset(c, v->elems[0], like), *y = b2l_ptr_offset(c, v->elems[1], like);
      return x && y ? nir_bcsel(&c->b, v->def, x, y) : NULL;
   }
   if (!v || v->kind != AIR_VAL_PTR || !b2l_ptr_same_memory(&v->ptr, like))
      return NULL;
   return v->ptr.offset ? v->ptr.offset : nir_imm_int(&c->b, 0);
}

/* B2L (B1L-0227): does this function hold a return jump anywhere */
static bool
b2l_has_return(nir_function_impl *impl)
{
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type == nir_instr_type_jump && nir_instr_as_jump(instr)->type == nir_jump_return)
            return true;
      }
   }
   return false;
}

/* B2L (B1L-0188): a phi of an aggregate is a tree of registers, one per leaf */
static struct air_val *
b2l_phi_agg_regs(struct air_ctx *c, nir_builder *entry, const struct air_type *t)
{
   if (t->kind == AIR_TYPE_STRUCT || t->kind == AIR_TYPE_ARRAY) {
      unsigned n = t->kind == AIR_TYPE_STRUCT ? t->num_members : (unsigned)t->count;
      struct air_val *v = air_val_agg(c, n);
      for (unsigned i = 0; i < n; i++) {
         v->elems[i] = b2l_phi_agg_regs(c, entry, t->kind == AIR_TYPE_STRUCT ? t->members[i] : t->elem);
         if (!v->elems[i])
            return NULL;
      }
      return v;
   }
   if (t->kind == AIR_TYPE_POINTER) {
      air_error(c, "instruction: a phi of an aggregate that holds a pointer");
      return NULL;
   }
   return air_val_ssa(c, nir_decl_reg(entry, air_nir_components(t), air_nir_bit_size(c, t), 0));
}

static struct air_val *
b2l_phi_agg_load(struct air_ctx *c, const struct air_val *regs)
{
   if (regs->kind != AIR_VAL_AGG)
      return air_val_ssa(c, nir_load_reg(&c->b, regs->def));
   struct air_val *v = air_val_agg(c, regs->num_elems);
   for (unsigned i = 0; i < regs->num_elems; i++)
      v->elems[i] = b2l_phi_agg_load(c, regs->elems[i]);
   return v;
}

static bool
b2l_phi_agg_store(struct air_ctx *c, const struct air_val *regs, const struct air_val *val)
{
   if (!val || val->kind == AIR_VAL_NONE)
      return true;   /* an undef member: nothing to carry */
   if (regs->kind != AIR_VAL_AGG) {
      if (val->kind != AIR_VAL_SSA || !val->def ||
          val->def->num_components != nir_intrinsic_num_components(nir_reg_get_decl(regs->def)))
         return air_error(c, "instruction: a phi of an aggregate one of whose leaves is not the value its type says");
      nir_store_reg(&c->b, val->def, regs->def);
      return true;
   }
   if (val->kind != AIR_VAL_AGG || val->num_elems != regs->num_elems)
      return air_error(c, "instruction: a phi of an aggregate whose operand is not that aggregate");
   for (unsigned i = 0; i < regs->num_elems; i++)
      if (!b2l_phi_agg_store(c, regs->elems[i], val->elems[i]))
         return false;
   return true;
}

/* beyond2lte: a phi between different textures (or samplers, or tables and buffers, each at a
 * constant offset). It has no bits either, but which of a few it is does: a register holds
 * the number of the one chosen, every edge stores its own (the phi stores at the end of
 * translate_body), and the phi is a chain of choices on it, last one unconditional. A load
 * through such a choice of memory loads from all of them (load_through_choice).
 */
#define AIR_PHI_CHOICES 16

/* beyond2lte: what a phi's operand resolved to, or NULL when it comes over a loop edge. A constant -- a constant
 * getelementptr into a table -- has no block to come from and is made when it is asked for. */
static struct air_val *
phi_operand(struct air_ctx *c, const struct air_value *v)
{
   struct hash_entry *e = _mesa_hash_table_search(c->values, v);
   return e ? e->data : air_value_as_constant(v) ? air_get(c, v) : NULL;
}

static bool
phi_choice_leaves(const struct air_val *v, struct air_val **leaf, unsigned *n)
{
   if (v && v->kind == AIR_VAL_PTR_SELECT && v->num_elems == 2)
      return phi_choice_leaves(v->elems[0], leaf, n) && phi_choice_leaves(v->elems[1], leaf, n);
   if (!v || v->kind != AIR_VAL_PTR)
      return false;
   if (v->ptr.class != AIR_PTR_TEXTURE && v->ptr.class != AIR_PTR_SAMPLER &&
       !((v->ptr.class == AIR_PTR_CONSTANT_DATA || v->ptr.class == AIR_PTR_UBO || v->ptr.class == AIR_PTR_SSBO) &&
         b2l_ptr_fixed(v)))
      return false;
   for (unsigned i = 0; i < *n; i++) {
      if (leaf[i]->ptr.class != v->ptr.class)
         return false;
      if (same_ptr(&leaf[i]->ptr, &v->ptr))
         return true;
   }
   if (*n == AIR_PHI_CHOICES)
      return false;
   leaf[(*n)++] = (struct air_val *)v;
   return true;
}

/* the number, in the phi's own chain, of what an operand names; NULL if it is not there */
static nir_def *
phi_choice_number(struct air_ctx *c, const struct air_val *phi, const struct air_val *v)
{
   if (v->kind == AIR_VAL_PTR_SELECT) {
      nir_def *x = phi_choice_number(c, phi, v->elems[0]);
      nir_def *y = phi_choice_number(c, phi, v->elems[1]);
      return x && y ? nir_bcsel(&c->b, v->def, x, y) : NULL;
   }
   for (unsigned i = 0; phi; i++) {
      const struct air_val *leaf = phi->kind == AIR_VAL_PTR_SELECT ? phi->elems[0] : phi;
      if (v->kind == AIR_VAL_PTR && same_ptr(&leaf->ptr, &v->ptr))
         return nir_imm_int(&c->b, i);
      phi = phi->kind == AIR_VAL_PTR_SELECT ? phi->elems[1] : NULL;
   }
   return NULL;
}

/* true when the phi is such a choice, and then it is set */
static bool
resolve_choice_phi(struct air_ctx *c, const struct air_inst *in, const bool *reachable)
{
   struct air_val *leaf[AIR_PHI_CHOICES];
   unsigned n = 0, real = 0;
   for (unsigned k = 0; k < in->num_operands; k++) {
      if (!in->targets[k] || !reachable[in->targets[k]->index])
         continue;
      struct air_val *v = phi_operand(c, in->operands[k]);
      if (!v || !phi_choice_leaves(v, leaf, &n))
         return false;   /* a loop's own edge, or something else */
   }
   bool one_memory = true;
   for (unsigned i = 0; i < n; i++)
      one_memory &= b2l_ptr_same_memory(&leaf[0]->ptr, &leaf[i]->ptr);
   if (one_memory)
      return false;   /* places in one piece of memory: resolve_pointer_phi keeps the offset */
   for (unsigned i = 0; i < n; i++)
      real += leaf[i]->ptr.class != AIR_PTR_TEXTURE || leaf[i]->ptr.binding != AIR_NULL_TEXTURE;
   if (real < 2)
      return false;   /* one texture, or one and null: resolve_pointer_phi's */

   nir_builder entry = nir_builder_at(nir_before_impl(c->b.impl));
   nir_def *reg = nir_decl_reg(&entry, 1, 32, 0);
   _mesa_hash_table_insert(c->phi_regs, in, reg);
   nir_def *which = nir_load_reg(&c->b, reg);
   struct air_val *v = leaf[n - 1];
   for (unsigned i = n - 1; i-- > 0;)
      v = air_val_ptr_select(c, nir_ieq_imm(&c->b, which, i), leaf[i], v);
   air_set(c, &in->base, v);
   return true;
}

static bool
resolve_pointer_phi(struct air_ctx *c, const struct air_inst *in, const bool *reachable)
{
   if (resolve_choice_phi(c, in, reachable))
      return true;
   bool b2l_reg = false;   /* B2L (B1L-0188): the offset differs between edges, or comes over a loop edge */
   struct air_val *first = NULL;
   struct air_val *null_tex = NULL;   /* B2L (B1L-0084) */
   for (unsigned k = 0; k < in->num_operands; k++) {
      if (!in->targets[k] || !reachable[in->targets[k]->index])
         continue;
      struct air_val *v = phi_operand(c, in->operands[k]);
      if (!v) {
         b2l_reg = true;   /* B2L (B1L-0188): checked against the resource when the stores are made */
         continue;
      }
      if (v && v->kind == AIR_VAL_PTR_SELECT && b2l_ptr_leaf(v) &&
          b2l_ptr_same_memory(&b2l_ptr_leaf(v)->ptr, &b2l_ptr_leaf(v)->ptr)) {   /* B2L (B1L-0190) */
         b2l_reg = true;
         if (!first)
            first = (struct air_val *)b2l_ptr_leaf(v);
         continue;
      }
      if (!v || v->kind != AIR_VAL_PTR)
         return air_error(c, "instruction: a phi of pointers one of whose operands is "
                             "%s", v && v->kind == AIR_VAL_PTR_SELECT
                                      ? "itself a pointer chosen at run time"
                                      : "not a resolved pointer");
      if (v->ptr.class == AIR_PTR_TEXTURE && v->ptr.binding == AIR_NULL_TEXTURE) {   /* B2L (B1L-0084): the null texture */
         null_tex = v;
         continue;
      }
      if (!first)
         first = v;
      else if (!same_ptr(&first->ptr, &v->ptr)) {
         if (!b2l_ptr_same_memory(&first->ptr, &v->ptr))
            return air_error(c, "instruction: a phi between pointers that name different "
                                "places, which would have to be chosen at run time");
         b2l_reg = true;
      }
   }
   if (b2l_reg) {   /* B2L (B1L-0188): one resource, the byte offset in a register */
      if (!first || !b2l_ptr_same_memory(&first->ptr, &first->ptr))
         return air_error(c, "instruction: a phi of pointers whose operand comes in over "
                             "a loop edge, so which resource it is depends on the "
                             "iteration");
      nir_builder entry = nir_builder_at(nir_before_impl(c->b.impl));
      nir_def *reg = nir_decl_reg(&entry, 1, 32, 0);
      _mesa_hash_table_insert(c->phi_regs, in, reg);
      struct air_ptr p = first->ptr;
      p.offset = nir_load_reg(&c->b, reg);
      air_set(c, &in->base, air_val_ptr(c, p));
      return true;
   }
   if (!first)
      first = null_tex;
   if (!first)
      return air_error(c, "instruction: a phi of pointers with no reachable operand");
   air_set(c, &in->base, first);
   return true;
}

static bool
translate_body(struct air_ctx *c)
{
   const struct air_function *f = c->fn;

   /* phis first: each becomes a register, loaded where the phi is and stored
    * at the end of every predecessor (docs/air.md: NIR's own
    * nir_lower_goto_ifs does the same to make an unstructured CFG safe) --
    * except a phi of POINTERS, which has no bits and is resolved where it
    * stands (resolve_pointer_phi). It gets no register, and the store loop at
    * the end skips a phi that has none.
    */
   nir_builder entry = nir_builder_at(nir_before_impl(c->b.impl));
   for (unsigned bi = 0; bi < f->num_blocks; bi++) {
      const struct air_block *blk = &f->blocks[bi];
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI || is_resolved_pointer(in->base.type))
            continue;
         /* A phi of an AGGREGATE, named here rather than by whatever notices
          * the consequence further down. A struct is a tree of values in this
          * translator and never a NIR value, so there is no register to carry
          * one across an edge; the honest form would be one phi per member,
          * which this does not build. Until it was named, a register of ZERO
          * bits was declared for it and the module failed later with
          * "a returned struct that was never built" -- true of the module, and
          * not what is wrong with it.
          */
         if (in->base.type->kind == AIR_TYPE_STRUCT ||
             in->base.type->kind == AIR_TYPE_ARRAY) {   /* B2L (B1L-0188): a tree of registers */
            struct air_val *regs = b2l_phi_agg_regs(c, &entry, in->base.type);
            if (!regs)
               return false;
            _mesa_hash_table_insert(c->phi_regs, in, regs);
            continue;
         }
         nir_def *reg = nir_decl_reg(&entry, air_nir_components(in->base.type),
                                     air_nir_bit_size(c, in->base.type), 0);
         _mesa_hash_table_insert(c->phi_regs, in, reg);
      }
   }

   /* NIR's first block is the function's first; the rest are made as they
    * are reached, and nir_lower_goto_ifs puts them in order afterwards
    */
   _mesa_hash_table_insert(c->blocks, &f->blocks[0], nir_start_block(c->b.impl));

   unsigned *order = rzalloc_array(c->mem_ctx, unsigned, MAX2(f->num_blocks, 1));
   unsigned num_order = reverse_post_order(c, f, order);
   bool *reachable = rzalloc_array(c->mem_ctx, bool, MAX2(f->num_blocks, 1));
   for (unsigned oi = 0; oi < num_order; oi++)
      reachable[order[oi]] = true;

   for (unsigned oi = 0; oi < num_order; oi++) {
      unsigned bi = order[oi];
      const struct air_block *blk = &f->blocks[bi];
      nir_block *nb = nir_block_of(c, blk);
      c->b.cursor = nir_after_block(nb);

      /* the phis of this block are its first instructions */
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI)
            continue;
         if (is_resolved_pointer(in->base.type)) {
            if (!resolve_pointer_phi(c, in, reachable))
               return false;
            continue;
         }
         struct hash_entry *e = _mesa_hash_table_search(c->phi_regs, in);
         if (in->base.type->kind == AIR_TYPE_STRUCT || in->base.type->kind == AIR_TYPE_ARRAY) {
            air_set(c, &in->base, b2l_phi_agg_load(c, e->data));   /* B2L (B1L-0188) */
            continue;
         }
         air_set(c, &in->base,
                 air_val_ssa(c, nir_load_reg(&c->b, e->data)));
      }

      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op == AIR_OP_PHI)
            continue;
         /* c->error as well as the return value: a refusal raised by something
          * that cannot report one upwards -- air_nir_bit_size, handed a width
          * NIR does not have -- must stop the walk here rather than let the
          * next instruction be built on top of it.
          */
         if (!translate_instruction(c, in) || c->error[0]) {
            /* say where, so the corpus report points at a line of the module */
            char where[64];
            snprintf(where, sizeof(where), " (block %u, instruction %u, opcode %u)",
                     bi, i, in->op);
            if (strlen(c->error) + strlen(where) < sizeof(c->error))
               strcat(c->error, where);
            return false;
         }
      }

      /* Where the phi stores of this block's successors go. A nop marks the
       * spot: without it, a block whose only instruction is its terminator
       * leaves the cursor at the end of the block, and a store put there
       * lands after the jump -- which NIR asserts on. vtn marks its blocks
       * the same way (vtn_cfg.c's end_nop).
       */
      nir_instr *end = &nir_nop(&c->b)->instr;
      nir_cursor at_end = nir_after_instr(end);
      _mesa_hash_table_insert(c->phi_cursors, blk,
                              ralloc_memdup(c->mem_ctx, &at_end, sizeof(at_end)));

      const struct air_inst *term = blk->insts[blk->num_insts - 1];
      switch (term->op) {
      case AIR_OP_RET:
         if (!emit_return(c, term))
            return false;
         nir_goto(&c->b, c->b.impl->end_block);
         break;
      case AIR_OP_BR:
         if (term->num_targets == 1) {
            nir_goto(&c->b, nir_block_of(c, term->targets[0]));
         } else {
            nir_def *cond = air_get_ssa(c, term->operands[0]);
            if (!cond)
               return false;
            if (term->targets[0] == term->targets[1])
               nir_goto(&c->b, nir_block_of(c, term->targets[0]));
            else
               nir_goto_if(&c->b, nir_block_of(c, term->targets[0]), cond,
                           nir_block_of(c, term->targets[1]));
         }
         break;
      case AIR_OP_SWITCH: {
         /* NIR has no switch, so the cases become a chain of nir_goto_if:
          * each test gets its own block, and the last one falls to the
          * default. nir_lower_goto_ifs structures the result like every other
          * branch this translator emits.
          *
          * What makes the chain safe is where the phi stores already are: all
          * of this block's successors' stores sit at phi_cursors[blk], above
          * the chain, and each successor's phis have registers of their own --
          * so storing on an edge the chain does not take writes a register
          * that the block actually entered never reads. That is the same
          * property the conditional br above relies on, and the reason a
          * switch needs no per-edge bookkeeping.
          */
         nir_def *cond = air_get_ssa(c, term->operands[0]);
         if (!cond)
            return false;
         nir_block *deflt = nir_block_of(c, term->targets[0]);
         unsigned n = term->num_targets - 1;
         for (unsigned k = 0; k < n; k++) {
            nir_def *val = air_get_ssa(c, term->operands[1 + k]);
            if (!val)
               return false;
            nir_block *dest = nir_block_of(c, term->targets[1 + k]);
            bool last = k + 1 == n;
            nir_block *next = deflt;
            if (!last) {
               next = nir_block_create(c->nir);
               exec_list_push_tail(&c->b.impl->body, &next->cf_node.node);
               next->cf_node.parent = &c->b.impl->cf_node;
            }
            /* a last case that goes where the default goes is not a branch at
             * all, and nir_goto_if with one block on both sides is what the
             * conditional br above refuses for the same reason
             */
            if (dest == next)
               nir_goto(&c->b, dest);
            else
               nir_goto_if(&c->b, dest, nir_ieq(&c->b, cond, val), next);
            if (!last)
               c->b.cursor = nir_after_block(next);
         }
         if (n == 0)
            nir_goto(&c->b, deflt);
         break;
      }
      case AIR_OP_UNREACHABLE:
         nir_goto(&c->b, c->b.impl->end_block);
         break;
      default:
         return air_error(c, "instruction: block %u ends with opcode %u", bi, term->op);
      }
   }

   /* the phi stores, now that every value exists */
   for (unsigned bi = 0; bi < f->num_blocks; bi++) {
      const struct air_block *blk = &f->blocks[bi];
      for (unsigned i = 0; i < blk->num_insts; i++) {
         const struct air_inst *in = blk->insts[i];
         if (in->op != AIR_OP_PHI)
            continue;
         struct hash_entry *re = _mesa_hash_table_search(c->phi_regs, in);
         if (!re)
            continue; /* a phi in an unreachable block, or one of pointers */
         for (unsigned k = 0; k < in->num_operands; k++) {
            struct hash_entry *ce = _mesa_hash_table_search(c->phi_cursors, in->targets[k]);
            if (!ce)
               continue; /* an edge from a block the entry cannot reach */
            c->b.cursor = *(nir_cursor *)ce->data;
            if (in->base.type->kind == AIR_TYPE_STRUCT || in->base.type->kind == AIR_TYPE_ARRAY) {
               struct air_val *av = air_get(c, in->operands[k]);   /* B2L (B1L-0188) */
               if (!av || !b2l_phi_agg_store(c, re->data, av))
                  return false;
               *(nir_cursor *)ce->data = c->b.cursor;
               continue;
            }
            if (is_resolved_pointer(in->base.type)) {   /* B2L (B1L-0188): the offset of the same resource */
               struct air_val *pv = air_get(c, in->operands[k]);
               struct hash_entry *me = _mesa_hash_table_search(c->values, &in->base);
               if (!pv)
                  return false;
               if (me && ((struct air_val *)me->data)->kind == AIR_VAL_PTR_SELECT) {   /* resolve_choice_phi */
                  nir_def *which = phi_choice_number(c, me->data, pv);
                  if (!which)
                     return air_error(c, "instruction: a phi of textures one of whose operands is "
                                         "not among them");
                  nir_store_reg(&c->b, which, re->data);
                  *(nir_cursor *)ce->data = c->b.cursor;
                  continue;
               }
               nir_def *po = me ? b2l_ptr_offset(c, pv, &((struct air_val *)me->data)->ptr) : NULL;
               if (!po)
                  return air_error(c, "instruction: a phi of pointers whose operand comes in over "
                                      "a loop edge and names another resource");
               nir_store_reg(&c->b, po, re->data);
               *(nir_cursor *)ce->data = c->b.cursor;
               continue;
            }
            nir_def *val = air_get_ssa(c, in->operands[k]);
            if (!val)
               return false;
            nir_store_reg(&c->b, val, re->data);
            /* later stores into the same block go after this one */
            *(nir_cursor *)ce->data = c->b.cursor;
         }
      }
   }
   return true;
}

/* -- module-scope variables --------------------------------------------- */

/* the index !air.function_constants gives this global, or -1 */
static int
function_constant_index(struct air_ctx *c, const struct air_global *g)
{
   const struct air_named_md *n = named_md(c->m, "air.function_constants");
   for (unsigned i = 0; i < (n ? n->num_ops : 0); i++) {
      const struct air_md *node = n->ops[i];
      if (!node || node->kind != AIR_MD_NODE || !node->num_ops)
         continue;
      if (!node->ops[0] || node->ops[0]->kind != AIR_MD_VALUE ||
          node->ops[0]->value != &g->base)
         continue;
      /* !{ptr @g, !"uint", !"name", i32 index, i1 true} */
      for (unsigned k = 1; k < node->num_ops; k++) {
         uint64_t idx;
         if (md_int(node, k, &idx))
            return (int)idx;
      }
      return -1;
   }
   return -1;
}

/* Decide what every global is: once per shader, because this appends inline
 * samplers to info->resources and lays out the shared and scratch memory. It
 * records rather than builds -- making the value needs a builder, and which
 * function's builder matters (see materialise_globals).
 */
/* The 64-bit `constexpr sampler` word, field by field (nir_air.h has where the
 * layout comes from and why it took three sources). Bit 63 marks the one-word
 * form; the two-word form of AIR 2.6 carries a LOD bias in the second word's
 * low 16 bits and no module of this corpus uses it, so it is reported rather
 * than decoded.
 */
/* B2L (B1L-0082): the state word of an inline sampler, from a plain integer or from the two-word form */
static bool
b2l_sampler_word(const struct air_value *v, uint64_t *w, unsigned depth)
{
   if (air_const_uint(v, w))
      return true;
   const struct air_constant *k = air_value_as_constant(v);
   if (!k || depth > 3)
      return false;
   if (k->ckind == AIR_CONST_NULL) {
      *w = 0;
      return true;
   }
   if (k->ckind == AIR_CONST_AGGREGATE && k->num_elems && k->elems)
      return b2l_sampler_word(k->elems[0], w, depth + 1);
   if (k->ckind == AIR_CONST_DATA && k->data) {
      *w = k->data[0];
      return true;
   }
   return false;
}

struct air_sampler_state
air_decode_sampler_state(uint64_t w)
{
#define FIELD(lo, n) ((unsigned)((w >> (lo)) & ((1ull << (n)) - 1)))
   struct air_sampler_state s = {
      .address = { FIELD(0, 3), FIELD(3, 3), FIELD(6, 3) },
      .mag_filter = FIELD(9, 2),
      .min_filter = FIELD(11, 2),
      .mip_filter = FIELD(13, 2),
      .pixel_coord = FIELD(15, 1) != 0,
      .compare_func = FIELD(16, 4),
      .max_anisotropy = FIELD(20, 4) + 1,
      .lod_min = FIELD(24, 16),
      .lod_max = FIELD(40, 16),
      .border_color = FIELD(56, 2),
      .reduction = FIELD(58, 2),
   };
#undef FIELD
   return s;
}

/* beyond2lte: the bytes of a constant as the shader's memory holds them; false for one that is not plain numbers */
static bool
flatten_constant(const struct air_module *m, const struct air_type *t, const struct air_value *v, uint8_t *out)
{
   if (v->kind == AIR_VALUE_FUNCTION) {   /* its number (is_function_pointer) */
      uint32_t n = function_number(m, v);
      memcpy(out, &n, sizeof(n));
      return n != 0;
   }
   const struct air_constant *k = air_value_as_constant(v);
   if (!k)
      return false;
   if (k->ckind == AIR_CONST_NULL || k->ckind == AIR_CONST_UNDEF || k->ckind == AIR_CONST_POISON)
      return true;   /* out is zeroed */
   if (k->ckind == AIR_CONST_INT || k->ckind == AIR_CONST_FLOAT) {
      unsigned bits = air_type_bit_size(t);
      if (bits > 64 || (bits != 1 && bits % 8))
         return false;
      memcpy(out, &k->u, MAX2(bits / 8, 1));
      return true;
   }
   if (k->ckind != AIR_CONST_AGGREGATE && k->ckind != AIR_CONST_DATA)
      return false;
   bool is_struct = t->kind == AIR_TYPE_STRUCT;
   if (is_struct ? k->ckind == AIR_CONST_DATA || k->num_elems != t->num_members
                 : (t->kind != AIR_TYPE_ARRAY && t->kind != AIR_TYPE_VECTOR) || k->num_elems != t->count)
      return false;
   uint64_t stride = 0;
   if (t->kind == AIR_TYPE_VECTOR) {
      if (air_type_bit_size(t->elem) % 8)
         return false;
      stride = air_type_bit_size(t->elem) / 8;
   } else if (!is_struct) {
      stride = air_type_alloc_size(m, t->elem);
   }
   for (unsigned i = 0; i < k->num_elems; i++) {
      uint8_t *at = out + (is_struct ? air_struct_member_offset(m, t, i) : i * stride);
      if (k->ckind == AIR_CONST_DATA)
         memcpy(at, &k->data[i], air_type_bit_size(t->elem) / 8);
      else if (!flatten_constant(m, is_struct ? t->members[i] : t->elem, k->elems[i], at))
         return false;
   }
   return true;
}

/* beyond2lte: a table up to this size becomes a tree of selects where its index is not known (lower_constant_table),
 * a larger one is written to scratch memory when the shader starts (store_initial_values) */
#define CONSTANT_TABLE_MAX 1024u

/* beyond2lte: append a constant global's bytes to the shader's constant data. Without this a table was planned as
 * scratch memory that nothing had written: VectorKit's blur read its 25 sample positions from there */
static void
plan_constant_table(struct air_ctx *c, struct air_global_plan *pl, const struct air_global *g, unsigned index)
{
   unsigned size = air_type_alloc_size(c->m, g->value_type);
   uint8_t *bytes = rzalloc_size(c->mem_ctx, MAX2(size, 1));
   pl->class = AIR_PTR_CONSTANT_DATA;
   pl->binding = index;
   if (!size || !flatten_constant(c->m, g->value_type, g->init, bytes))
      return;   /* table_size 0: only a load of it is an error */
   nir_shader *nir = c->nir;
   pl->table_base = ALIGN_POT(nir->constant_data_size, 16);
   pl->table_size = size;
   nir->constant_data = rerzalloc_size(nir, nir->constant_data, nir->constant_data_size, pl->table_base + size);
   memcpy((uint8_t *)nir->constant_data + pl->table_base, bytes, size);
   nir->constant_data_size = pl->table_base + size;
}

/* beyond2lte: the values a global in scratch memory starts with, before the static initializers run */
static void
store_initial_values(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      const struct air_global_plan *pl = &c->global_plan[i];
      const struct air_global *g = c->m->globals[i];
      if (pl->skip || pl->class != AIR_PTR_SCRATCH || !g->init)
         continue;
      const struct air_constant *k = air_value_as_constant(g->init);
      if (k && (k->ckind == AIR_CONST_UNDEF || k->ckind == AIR_CONST_POISON || (k->ckind == AIR_CONST_NULL && !g->is_const)))
         continue;   /* a static initializer writes it */
      unsigned size = air_type_alloc_size(c->m, g->value_type);
      uint8_t *bytes = rzalloc_size(c->mem_ctx, MAX2(size, 1));
      if (!flatten_constant(c->m, g->value_type, g->init, bytes)) {
         air_error(c, "interface: a variable whose first value is not plain numbers");
         return;
      }
      for (unsigned at = 0; at < size;) {
         unsigned bits = size - at >= 4 ? 32 : 8;
         unsigned comps = bits == 32 ? MIN2((size - at) / 4, 4) : 1;
         nir_const_value v[4] = { 0 };
         for (unsigned k2 = 0; k2 < comps; k2++)
            memcpy(&v[k2], bytes + at + k2 * bits / 8, bits / 8);
         nir_store_scratch(&c->b, nir_build_imm(&c->b, comps, bits, v), nir_imm_int(&c->b, pl->offset + at),
                           .align_mul = bits / 8, .write_mask = BITFIELD_MASK(comps));
         at += comps * bits / 8;
      }
   }
}

static nir_def *
constant_table_tree(nir_builder *b, const nir_intrinsic_instr *load, nir_def *index, unsigned step, unsigned lo,
                    unsigned hi)
{
   if (hi - lo > 1) {
      unsigned mid = (lo + hi) / 2;
      nir_def *x = constant_table_tree(b, load, index, step, lo, mid);
      nir_def *y = constant_table_tree(b, load, index, step, mid, hi);
      return nir_bcsel(b, nir_ult_imm(b, index, mid), x, y);
   }
   const uint8_t *table = (const uint8_t *)b->shader->constant_data + nir_intrinsic_base(load);
   unsigned bytes = load->def.bit_size / 8;
   nir_const_value v[NIR_MAX_VEC_COMPONENTS] = { 0 };
   for (unsigned i = 0; i < load->def.num_components; i++)
      if (lo * step + (i + 1) * bytes <= nir_intrinsic_range(load))
         memcpy(&v[i], table + lo * step + i * bytes, bytes);
   return nir_build_imm(b, load->def.num_components, load->def.bit_size, v);
}

/* beyond2lte: panfrost has no load_constant, so a load at an index known only at run time chooses among the values */
static bool
lower_constant_table(nir_builder *b, nir_intrinsic_instr *load, UNUSED void *data)
{
   if (load->intrinsic != nir_intrinsic_load_constant)
      return false;
   unsigned step = MAX2(nir_intrinsic_align_mul(load), 1);
   b->cursor = nir_before_instr(&load->instr);
   nir_def *index = nir_ushr_imm(b, load->src[0].ssa, util_logbase2(step));
   nir_def_replace(&load->def, constant_table_tree(b, load, index, step, 0,
                                                   DIV_ROUND_UP(nir_intrinsic_range(load), step)));
   return true;
}

/* beyond2lte: a texture or a sampler declared at program scope with an index of its own, `constant texture2d<half>
 * lut [[texture(9)]];`. !air.global_bindings gives the global and a node like an argument's; it is bound like one.
 * Before allocate_argbuf_indices, whose numbers start after every direct binding. */
static void
bind_globals(struct air_ctx *c)
{
   const struct air_named_md *n = named_md(c->m, "air.global_bindings");
   for (unsigned i = 0; i < (n ? n->num_ops : 0) && !c->error[0]; i++) {
      const struct air_md *b = n->ops[i];
      const struct air_md *node = b && b->num_ops == 3 ? b->ops[2] : NULL;
      if (!node || node->kind != AIR_MD_NODE || !b->ops[1] || b->ops[1]->kind != AIR_MD_VALUE ||
          b->ops[1]->value->kind != AIR_VALUE_GLOBAL) {
         air_error(c, "interface: a program-scope binding of a form this frontend does not know");
         return;
      }
      const char *name = md_key_str(node, "air.arg_name");
      bool texture = md_key(node, "air.texture") >= 0, sampler = md_key(node, "air.sampler") >= 0;
      uint64_t index = 0, count = 1;
      int at = md_key(node, "air.location_index");
      if ((!texture && !sampler) || !md_int(node, at + 1, &index) || (md_int(node, at + 2, &count) && count != 1)) {
         air_error(c, "interface: %s, bound at program scope, is not one texture or one sampler", name ? name : "?");
         return;
      }
      bool write = texture && (md_key(node, "air.write") >= 0 || md_key(node, "air.read_write") >= 0);
      struct air_val *v = air_val_ptr(c, (struct air_ptr){
         .class = texture ? AIR_PTR_TEXTURE : AIR_PTR_SAMPLER, .binding = index, .is_image = write });
      add_resource(c, sampler ? AIR_RESOURCE_SAMPLER : write ? AIR_RESOURCE_IMAGE : AIR_RESOURCE_TEXTURE, index, 0,
                   sampler || md_key(node, "air.sample") >= 0 || md_key(node, "air.read") >= 0 ||
                      md_key(node, "air.read_write") >= 0, write, ~0u, node);
      _mesa_hash_table_insert(c->globals, b->ops[1]->value, v);
   }
}

static void
plan_globals(struct air_ctx *c)
{
   c->global_plan = rzalloc_array(c->mem_ctx, struct air_global_plan,
                                  MAX2(c->m->num_globals, 1));
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      struct air_global_plan *pl = &c->global_plan[i];
      const struct air_global *g = c->m->globals[i];
      const char *name = g->base.name ? g->base.name : "";

      /* llvm.compiler.used and llvm.global_ctors are lists for the linker,
       * not memory the shader reads
       */
      if (!strncmp(name, "llvm.", 5)) {
         pl->skip = true;
         continue;
      }

      struct hash_entry *bound = _mesa_hash_table_search(c->globals, &g->base);
      if (bound) {
         const struct air_ptr *p = &((struct air_val *)bound->data)->ptr;
         pl->class = p->class;
         pl->binding = p->binding;
         pl->is_image = p->is_image;
      } else if (g->externally_initialized) {
         int idx = function_constant_index(c, g);
         if (idx < 0) {
            air_error(c, "interface: an externally initialized variable that is not a "
                         "function constant");
            return;
         }
         pl->class = AIR_PTR_FUNCTION_CONSTANT;
         pl->binding = idx;
      } else if (!strncmp(name, "__air_sampler_state", 19)) {
         /* A sampler the shader declares itself. It needs a real index, not a
          * sentinel: the Adreno's texture instruction holds the sampler in a
          * four-bit field, and ~0u there asserts in ir3's encoder. The index
          * goes after the API's samplers, and the runtime creates the sampler
          * from the state word (docs/air.md section 7.7).
          */
         unsigned next = 0;
         for (unsigned k = 0; k < c->info->num_resources; k++)
            if (c->info->resources[k].kind == AIR_RESOURCE_SAMPLER)
               next = MAX2(next, c->info->resources[k].index + 1);
         pl->class = AIR_PTR_SAMPLER;
         pl->binding = next;

         uint64_t word = 0;
         if (g->init && !b2l_sampler_word(g->init, &word, 0)) {
            const struct air_constant *k = air_value_as_constant(g->init);
            air_error(c, "interface: an inline sampler whose state is not a constant (B2L: constant kind %d, "
                         "type kind %d)", k ? (int)k->ckind : -1, g->init->type ? (int)g->init->type->kind : -1);
            return;
         }
         struct air_shader_info *info = c->info;
         info->resources = reralloc(c->mem_ctx, info->resources, struct air_resource,
                                    info->num_resources + 1);
         info->resources[info->num_resources++] = (struct air_resource) {
            .kind = AIR_RESOURCE_SAMPLER, .index = next, .read = true,
            .param = ~0u, .name = name,
            .inline_sampler = true, .sampler_state = word,
            .sampler = air_decode_sampler_state(word),
            /* not through add_resource, so the "no group" value has to be
             * written here: a zeroed field would read as group 0, and a zeroed
             * argbuf_set as "member 0 of the set at Metal index 0" */
            .raster_order_group = -1,
            .argbuf_set = ~0u, .argbuf_id = ~0u,
         };
      } else if (g->addrspace == 3) {
         /* a static threadgroup array */
         unsigned align = MAX2(g->align, air_type_abi_align(c->m, g->value_type));
         c->shared_size = ALIGN_POT(c->shared_size, MAX2(align, 1));
         pl->class = AIR_PTR_SHARED;
         pl->offset = c->shared_size;
         pl->has_offset = true;
         c->shared_size += air_type_alloc_size(c->m, g->value_type);
      } else if (g->is_const && g->init && air_type_alloc_size(c->m, g->value_type) <= CONSTANT_TABLE_MAX) {
         plan_constant_table(c, pl, g, i);
      } else {
         /* a program-scope variable: private to the invocation, written by
          * the static initializers below
          */
         unsigned align = MAX2(g->align, air_type_abi_align(c->m, g->value_type));
         c->scratch_size = ALIGN_POT(c->scratch_size, MAX2(align, 1));
         pl->class = AIR_PTR_SCRATCH;
         pl->offset = c->scratch_size;
         pl->has_offset = true;
         c->scratch_size += air_type_alloc_size(c->m, g->value_type);
      }
   }
}

/* Build the globals as values of the function being translated now. Called for
 * the entry point and again for every callee, because the byte offset is an
 * nir_def and a def belongs to one impl: handing a callee the entry point's
 * defs is what crashed nir_repair_ssa. Module-level constants need no such
 * care -- air_get materialises one on demand in whatever builder asks.
 */
static void
materialise_globals(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_globals; i++) {
      const struct air_global_plan *pl = &c->global_plan[i];
      if (pl->skip)
         continue;
      const struct air_global *g = c->m->globals[i];
      struct air_ptr p = {
         .pointee = g->value_type,
         .class = pl->class,
         .binding = pl->binding,
         .is_image = pl->is_image,
         .offset = pl->has_offset ? nir_imm_int(&c->b, pl->offset) : NULL,
      };
      air_set(c, &g->base, air_val_ptr(c, p));
   }
}

/* The functions of @llvm.global_ctors, inlined at the top of the entry point:
 * this is where a function constant turns into the program-scope variable the
 * body reads (AV1SW computes kPixelShift from kBitDepth that way).
 */
static void
run_static_initializers(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const struct air_function *f = c->m->functions[i];
      if (f->is_declaration || !f->section || strcmp(f->section, "air.static_init"))
         continue;
      if (f->num_args) {
         air_error(c, "interface: a static initializer with arguments");
         return;
      }
      if (f->num_blocks != 1) {
         /* A static initializer with branches cannot be translated in place:
          * the CFG walk owns the impl's start block, so running it a second
          * time in the same impl would map two AIR blocks onto it. It becomes
          * a nir_function instead and the entry point calls it, which is the
          * machinery a call of another function in the module already uses,
          * and nir_inline_functions folds it back in afterwards. The globals
          * it writes are at the offsets plan_globals decided, which is one
          * plan for the whole module, so the callee's stores and the entry
          * point's loads reach the same scratch.
          *
          * These are the GL-on-Metal fragment shaders, whose initializer
          * decides 58 function constants and has a switch in it -- which is
          * also why this could not be reached before the reader learnt to read
          * one.
          */
         nir_function *fn = translate_callee(c, f, NULL, NULL);
         if (!fn)
            return;   /* translate_callee has said why */
         nir_builder_instr_insert(&c->b, &nir_call_instr_create(c->nir, fn)->instr);
         continue;
      }
      /* its instructions, in place, without its ret */
      const struct air_block *blk = &f->blocks[0];
      for (unsigned k = 0; k < blk->num_insts; k++) {
         const struct air_inst *in = blk->insts[k];
         if (in->op == AIR_OP_RET)
            continue;
         if (!translate_instruction(c, in))
            return;
      }
   }
}

/* -- the entry point ---------------------------------------------------- */

nir_shader *
air_to_nir(void *mem_ctx, const void *bitcode, size_t size, const char *entry_point,
           const struct air_to_nir_options *options,
           const nir_shader_compiler_options *nir_options,
           struct air_shader_info *info, const char **error)
{
   void *ctx = ralloc_context(mem_ctx);
   struct air_shader_info local_info = { 0 };
   struct air_ctx c = {
      .mem_ctx = ctx,
      .options = options,
      .info = info ? info : &local_info,
   };
   memset(c.info, 0, sizeof(*c.info));

   const char *read_error = NULL;
   c.m = air_module_read(ctx, bitcode, size, &read_error);
   if (!c.m) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "reader: %s", read_error);
      ralloc_free(ctx);
      return NULL;
   }
   /* B2L (B1L-0234): the linked modules' globals and defined functions join this module's */
   for (unsigned l = 0; options && l < options->b2l_num_linked; l++) {
      const struct air_module *lm = air_module_read(ctx, options->b2l_linked[l], options->b2l_linked_size[l],
                                                    &read_error);
      if (!lm) {
         if (error)
            *error = ralloc_asprintf(mem_ctx, "reader: linked function %u: %s", l, read_error);
         ralloc_free(ctx);
         return NULL;
      }
      struct air_module *mm = (struct air_module *)c.m;
      struct air_global **g = ralloc_array(ctx, struct air_global *, mm->num_globals + lm->num_globals + 1);
      memcpy(g, mm->globals, mm->num_globals * sizeof(*g));
      memcpy(g + mm->num_globals, lm->globals, lm->num_globals * sizeof(*g));
      mm->globals = g;
      mm->num_globals += lm->num_globals;
      struct air_function **f = ralloc_array(ctx, struct air_function *, mm->num_functions + lm->num_functions + 1);
      memcpy(f, mm->functions, mm->num_functions * sizeof(*f));
      unsigned nf = mm->num_functions;
      for (unsigned i = 0; i < lm->num_functions; i++)
         if (!lm->functions[i]->is_declaration && lm->functions[i]->num_blocks)
            f[nf++] = lm->functions[i];
      mm->functions = f;
      mm->num_functions = nf;
   }

   const struct air_md *entry = NULL;
   int stage = module_stage(c.m, &entry);
   if (stage == -2) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: no entry point metadata");
      ralloc_free(ctx);
      return NULL;
   }
   /* air.visible: a library function, linked into its caller at pipeline time
    * (docs/air.md section 7.5). Not an entry point, so not a shader -- unless
    * the caller asks for the generated wrapper, which makes one compute shader
    * whose only job is to call it (wrap_library_function).
    */
   bool wrap = false;
   if (stage == MESA_SHADER_NONE) {
      if (!options || !options->library_wrapper) {
         if (error)
            *error = ralloc_strdup(mem_ctx,
                                   "stage: air.visible, a library function (not yet)");
         ralloc_free(ctx);
         return NULL;
      }
      stage = MESA_SHADER_COMPUTE;
      wrap = true;
   }

   if (!entry->num_ops || !entry->ops[0] || entry->ops[0]->kind != AIR_MD_VALUE ||
       entry->ops[0]->value->kind != AIR_VALUE_FUNCTION) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: entry point metadata without a function");
      ralloc_free(ctx);
      return NULL;
   }
   const struct air_function *fn = (const struct air_function *)entry->ops[0]->value;
   if (entry_point && strcmp(entry_point, fn->base.name ? fn->base.name : "")) {
      if (error)
         *error = ralloc_asprintf(mem_ctx, "stage: this module's entry point is %s",
                                  fn->base.name);
      ralloc_free(ctx);
      return NULL;
   }
   if (fn->is_declaration) {
      if (error)
         *error = ralloc_strdup(mem_ctx, "stage: the entry point has no body");
      ralloc_free(ctx);
      return NULL;
   }
   c.fn = fn;

   c.nir = nir_shader_create(mem_ctx, stage, nir_options, NULL);
   c.nir->info.name = ralloc_strdup(c.nir, fn->base.name ? fn->base.name : "air");
   c.nir->info.internal = false;
   c.fns = _mesa_pointer_hash_table_create(ctx);
   nir_function *main = nir_function_create(c.nir, "main");
   main->is_entrypoint = true;
   c.b = nir_builder_at(nir_before_impl(nir_function_impl_create(main)));
   c.b.impl->structured = false;
   c.const_cursor = nir_before_impl(c.b.impl);

   c.values = _mesa_pointer_hash_table_create(ctx);
   c.globals = _mesa_pointer_hash_table_create(ctx);
   c.blocks = _mesa_pointer_hash_table_create(ctx);
   c.phi_cursors = _mesa_pointer_hash_table_create(ctx);
   c.phi_regs = _mesa_pointer_hash_table_create(ctx);
   c.num_params = fn->num_args;
   c.params = rzalloc_array(ctx, struct air_val *, MAX2(c.num_params, 1));

   c.info->stage = stage;
   c.info->entry_point = fn->base.name;

   /* the outputs: fields of the returned struct, in order. A wrapped library
    * function has none of this: its result is a value the wrapper stores to a
    * buffer, not a shader output, and its own metadata uses air.visible_input
    * and air.visible_output rather than the keys translate_input reads.
    */
   const struct air_md *out_node = (!wrap && entry->num_ops > 1) ? entry->ops[1] : NULL;
   const struct air_type *rt = fn->fn_type->elem;
   unsigned num_fields = wrap ? 0 :
                         rt->kind == AIR_TYPE_STRUCT ? rt->num_members :
                         rt->kind == AIR_TYPE_VOID ? 0 : 1;
   c.num_outputs = num_fields;
   c.outputs = rzalloc_array(ctx, __typeof__(*c.outputs), MAX2(num_fields, 1));

   unsigned next_out_varying = 0, next_in_varying = 0;
   if (out_node && out_node->num_ops != num_fields && num_fields) {
      air_error(&c, "interface: %u outputs for %u result fields", out_node->num_ops,
                num_fields);
   } else {
      for (unsigned i = 0; i < num_fields && !c.error[0]; i++) {
         const struct air_type *ft = rt->kind == AIR_TYPE_STRUCT ? rt->members[i] : rt;
         if (!out_node || i >= out_node->num_ops || !out_node->ops[i]) {
            air_error(&c, "interface: result field %u has no metadata", i);
            break;
         }
         translate_output(&c, out_node->ops[i], i, ft, &next_out_varying);
      }
   }

   /* the inputs */
   const struct air_md *in_node = (!wrap && entry->num_ops > 2) ? entry->ops[2] : NULL;
   for (unsigned i = 0; i < (in_node ? in_node->num_ops : 0) && !c.error[0]; i++)
      translate_input(&c, in_node->ops[i], &next_in_varying);

   if (!c.error[0])
      bind_globals(&c);

   /* Now that every direct argument's Metal index is known, the members of the
    * argument buffers can be given bindings that cannot collide with them --
    * and before plan_globals, so that a shader's own `constexpr sampler` still
    * comes after every sampler the API binds.
    */
   if (!c.error[0] && c.num_argbufs)
      allocate_argbuf_indices(&c);

   /* the entry point's parameters, as the body will read them */
   for (unsigned i = 0; i < (wrap ? 0 : c.num_params) && !c.error[0]; i++) {
      if (c.params[i])
         air_set(&c, &fn->args[i], c.params[i]);
      else
         air_error(&c, "interface: parameter %u has no metadata", i);
   }

   if (!c.error[0])
      plan_globals(&c);
   if (!c.error[0])
      materialise_globals(&c);
   if (!c.error[0])
      store_initial_values(&c);
   if (!c.error[0])
      run_static_initializers(&c);

   if (!c.error[0]) {
      if (wrap) {
         /* air.visible's second operand is the result node, whose one entry
          * carries air.visible_output and the type's name
          */
         const struct air_md *rn = entry->num_ops > 1 ? entry->ops[1] : NULL;
         wrap_library_function(&c, rn && rn->num_ops ? rn->ops[0] : NULL,
                               entry->num_ops > 2 ? entry->ops[2] : NULL);
      }
      else
         translate_body(&c);
   }

   if (c.error[0]) {
      if (error)
         *error = ralloc_strdup(mem_ctx, c.error);
      ralloc_free(c.nir);
      ralloc_free(ctx);
      return NULL;
   }

   /* What the shader expects to be bound, as NIR counts it: Metal's indices
    * are the binding numbers, so a shader using [[buffer(14)]] alone still
    * declares fifteen UBOs. ir3 and NIR's own passes read these.
    */
   for (unsigned i = 0; i < c.info->num_resources; i++) {
      const struct air_resource *r = &c.info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
         c.nir->info.num_ubos = MAX2(c.nir->info.num_ubos, r->index + 1);
         break;
      case AIR_RESOURCE_DEVICE_BUFFER:
         c.nir->info.num_ssbos = MAX2(c.nir->info.num_ssbos, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
         c.nir->info.num_textures = MAX2(c.nir->info.num_textures, r->index + 1);
         BITSET_SET(c.nir->info.textures_used, r->index);
         break;
      case AIR_RESOURCE_IMAGE:
         c.nir->info.num_images = MAX2(c.nir->info.num_images, r->index + 1);
         BITSET_SET(c.nir->info.images_used, r->index);
         if (r->level_slots) {   /* beyond2lte: and one slot a mip level (air_resource.level_slots) */
            c.nir->info.num_images = MAX2(c.nir->info.num_images, r->level_slots + AIR_IMAGE_LEVELS);
            BITSET_SET_RANGE(c.nir->info.images_used, r->level_slots,
                             r->level_slots + AIR_IMAGE_LEVELS - 1);
         }
         break;
      default:
         break;
      }
   }

   c.nir->scratch_size = c.scratch_size;
   c.nir->info.shared_size = c.shared_size;
   c.info->threadgroup_bytes = c.shared_size;
   c.nir->info.io_lowered = false;
   if (stage == MESA_SHADER_COMPUTE) {
      /* the threadgroup size is a dispatch argument, not a shader constant */
      c.nir->info.workgroup_size_variable = true;
   }

   nir_lower_goto_ifs(c.nir);

   /* Fold in any function of the module the shader called, and then drop the
    * callees. This has to come after nir_lower_goto_ifs and not before: this
    * translator emits an unstructured CFG, and nir_inline_functions walks the
    * control-flow tree, which asserts on one. The pass order inside is the one
    * nir_functions.c prescribes -- inline, then nir_opt_deref to undo the cast
    * a pointer parameter leaves behind, then delete everything but the entry
    * point, which every consumer of this NIR assumes.
    */
   if (_mesa_hash_table_num_entries(c.fns)) {
      /* B2L (B1L-0227): a callee's early return becomes structured flow first, as nir_inline_function_impl requires;
       * inlined as a jump it returned from the whole shader (B1L-0188's crash in bi_emit_jump, B1L-0190's early exit).
       * Only a function that has a return: the pass reshapes even one without (QuartzCore's NIR, which has none, stays
       * byte for byte that of B1L-0226); fa16dhmha4's entry point has one of its own too, which Bifrost cannot emit */
      nir_foreach_function_impl(b2l_impl, c.nir) {
         if (b2l_has_return(b2l_impl))
            nir_lower_returns_impl(b2l_impl);
      }
      NIR_PASS(_, c.nir, nir_inline_functions);
      NIR_PASS(_, c.nir, nir_opt_deref);
      nir_remove_non_entrypoints(c.nir);
      NIR_PASS(_, c.nir, nir_lower_variable_initializers, nir_var_function_temp);
      NIR_PASS(_, c.nir, nir_split_var_copies);
      NIR_PASS(_, c.nir, nir_lower_var_copies);
      NIR_PASS(_, c.nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, c.nir, nir_opt_dce);
   }

   if (c.nir->constant_data_size) {   /* beyond2lte: the constant tables; a shader without one is not touched */
      NIR_PASS(_, c.nir, nir_opt_constant_folding);
      NIR_PASS(_, c.nir, nir_shader_intrinsics_pass, lower_constant_table, nir_metadata_control_flow, NULL);
      ralloc_free(c.nir->constant_data);
      c.nir->constant_data = NULL;
      c.nir->constant_data_size = 0;
   }

   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));

   if (info) {
      /* The info's arrays live under mem_ctx, not under the scratch context --
       * and so must every STRING in them, which is the part this used to get
       * wrong. `air_md_string` returns a NUL-terminated copy allocated as a
       * child of the metadata node it came from, so every `air.arg_name` and
       * `air.arg_type_name` in here pointed into the module, which is under
       * `ctx`, which is freed three lines below. The caller was handed
       * pointers into freed memory and mostly got away with it, because the
       * bytes usually survive; what it looks like when they do not is
       * `--interface` printing `name=on=1` for an attribute whose name is
       * `texcoord1`, which is how this was found -- vattrcheck.py counted four
       * attributes in a three-attribute shader because two garbled lines each
       * carried a stray tab.
       *
       * vertex_attributes was not copied at all, which was the same bug with
       * no bytes left to get away with.
       */
      if (info->num_resources) {
         info->resources = ralloc_memdup(mem_ctx, info->resources,
                                         info->num_resources * sizeof(*info->resources));
         for (unsigned i = 0; i < info->num_resources; i++) {
            info->resources[i].name = ralloc_strdup(mem_ctx, info->resources[i].name);
            info->resources[i].type_name =
               ralloc_strdup(mem_ctx, info->resources[i].type_name);
         }
      }
      if (info->num_varyings) {
         info->varyings = ralloc_memdup(mem_ctx, info->varyings,
                                        info->num_varyings * sizeof(*info->varyings));
         for (unsigned i = 0; i < info->num_varyings; i++)
            info->varyings[i].name = ralloc_strdup(mem_ctx, info->varyings[i].name);
      }
      if (info->num_vertex_attributes) {
         info->vertex_attributes =
            ralloc_memdup(mem_ctx, info->vertex_attributes,
                          info->num_vertex_attributes * sizeof(*info->vertex_attributes));
         for (unsigned i = 0; i < info->num_vertex_attributes; i++) {
            struct air_vertex_attribute *a = &info->vertex_attributes[i];
            a->name = ralloc_strdup(mem_ctx, a->name);
            a->type_name = ralloc_strdup(mem_ctx, a->type_name);
            a->function_constant = ralloc_strdup(mem_ctx, a->function_constant);
         }
      }
      if (info->num_notes) {
         info->notes = ralloc_memdup(mem_ctx, info->notes,
                                     info->num_notes * sizeof(*info->notes));
         for (unsigned i = 0; i < info->num_notes; i++)
            info->notes[i] = ralloc_strdup(mem_ctx, info->notes[i]);
      }
      info->entry_point = ralloc_strdup(mem_ctx, info->entry_point);
   }
   ralloc_free(ctx);
   if (error)
      *error = NULL;
   return c.nir;
}
