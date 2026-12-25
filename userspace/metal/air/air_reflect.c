/*
 * Copyright © 2026 beyond2lte-ios contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * What a stitchable function takes and returns, in Metal's own numbers
 * (air_metal.h, rwa_module_signature).
 *
 * Metal asks its compiler service for this and the port has none, so
 * -[MTLFunction arguments] of such a function was nil and Core Image, which
 * counts on it, wrote through a null pointer. The compiler's answer is only a
 * reading of the function's own metadata:
 *
 *   !air.visible = !{!f}
 *   !f = !{ptr @name, <outputs>, <inputs>, !{!"air.stitching_info", <return>, <argument>...}}
 *   <argument> = !{!"air.stitching_argument", <stitching type>, !"name"}
 *   <stitching type> = !{!"air.stitching_type", <type>, ...}
 *   <type> = !{!"air.float_type" | !"air.vector_type" | ..., size, align, qualifiers, ...}
 *
 * The inputs list beside it is not used: it holds the arguments after the
 * structs were taken apart, and Metal answers with the ones in the source.
 *
 * Below it, rwa_module_reflection: a vertex, fragment or kernel function's bindings, from
 *
 *   !air.kernel = !{!{ptr @name, <outputs>, !{<input>...}}}
 *   <input> = !{i32 n, !"air.buffer", !"air.location_index", i32 index, i32 span, !"air.read", ...}
 */

#include "air_metal.h"
#include "air_module.h"

#include <stdio.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"

/* MTLDataType. A scalar's number is followed by its vectors of 2, 3 and 4. */
enum {
   DT_NONE = 0,
   DT_STRUCT = 1,
   DT_ARRAY = 2,
   DT_FLOAT = 3,
   DT_FLOAT2X2 = 7,
   DT_HALF = 16,
   DT_HALF2X2 = 20,
   DT_TEXTURE = 58,
   DT_SAMPLER = 59,
   DT_POINTER = 60,
   DT_VOID = 61,
};

static const struct { const char *name; unsigned data_type; } scalars[] = {
   { "air.float_type", DT_FLOAT }, { "air.half_type", DT_HALF },
   { "air.int_type", 29 },         { "air.uint_type", 33 },
   { "air.short_type", 37 },       { "air.ushort_type", 41 },
   { "air.char_type", 45 },        { "air.uchar_type", 49 },
   { "air.bool_type", 53 },        { "air.long_type", 81 },
   { "air.ulong_type", 85 },       { "air.bfloat_type", 121 },
};

static const struct air_md *
op_node(const struct air_md *n, unsigned i)
{
   return n && n->kind == AIR_MD_NODE && i < n->num_ops && n->ops[i] &&
          n->ops[i]->kind == AIR_MD_NODE ? n->ops[i] : NULL;
}

static const char *
op_str(const struct air_md *n, unsigned i)
{
   return n && n->kind == AIR_MD_NODE && i < n->num_ops && n->ops[i] &&
          n->ops[i]->kind == AIR_MD_STRING ? air_md_string(n->ops[i]) : NULL;
}

static bool
op_uint(const struct air_md *n, unsigned i, uint64_t *out)
{
   return n && n->kind == AIR_MD_NODE && i < n->num_ops && n->ops[i] &&
          n->ops[i]->kind == AIR_MD_VALUE && air_const_uint(n->ops[i]->value, out);
}

static unsigned
scalar_type(const struct air_md *type)
{
   const char *kind = op_str(type, 0);

   for (unsigned i = 0; kind && i < ARRAY_SIZE(scalars); i++)
      if (!strcmp(kind, scalars[i].name))
         return scalars[i].data_type;
   return DT_NONE;
}

/* One type's MTLDataType; DT_NONE, as Metal answers, for one that has none (an enum) */
static unsigned
data_type(const struct air_md *type)
{
   const char *kind = op_str(type, 0);
   uint64_t a, b;

   if (!kind)
      return DT_NONE;
   if (!strcmp(kind, "air.vector_type") || !strcmp(kind, "air.packed_vector_type")) {
      unsigned s = scalar_type(op_node(type, 4));
      return s && op_uint(type, 5, &a) && a >= 1 && a <= 4 ? s + (unsigned)a - 1 : DT_NONE;
   }
   if (!strcmp(kind, "air.matrix_type")) {
      unsigned s = scalar_type(op_node(type, 4));
      if ((s != DT_FLOAT && s != DT_HALF) || !op_uint(type, 5, &a) || !op_uint(type, 6, &b) ||
          a < 2 || a > 4 || b < 2 || b > 4)
         return DT_NONE;
      return (s == DT_FLOAT ? DT_FLOAT2X2 : DT_HALF2X2) + (unsigned)((a - 2) * 3 + b - 2);
   }
   if (!strcmp(kind, "air.struct_type"))
      return DT_STRUCT;
   if (!strcmp(kind, "air.array_type"))
      return DT_ARRAY;
   if (!strcmp(kind, "air.sampler_type"))
      return DT_SAMPLER;
   if (!strcmp(kind, "air.pointer_type") || strstr(kind, "_reference_type"))
      return DT_POINTER;
   if (!strncmp(kind, "air.texture", 11) || !strncmp(kind, "air.depth", 9))
      return DT_TEXTURE;
   return scalar_type(type);
}

static bool
fits(char *to, size_t size, const char *from)
{
   return (size_t)snprintf(to, size, "%s", from ? from : "") < size;
}

/* `node` is an air.stitching_type; false when the caller's struct is too small for it */
static bool
read_type(const struct air_md *node, struct rwa_signature_type *out)
{
   const struct air_md *type = op_node(node, 1);

   out->data_type = data_type(type);
   if (out->data_type != DT_STRUCT)
      return true;

   const struct air_md *fields = op_node(type, 5);
   if (!fits(out->name, sizeof(out->name), op_str(type, 4)))
      return false;
   for (unsigned i = 0; i < (fields ? fields->num_ops : 0); i++) {
      const struct air_md *f = op_node(fields, i);
      const char *kind = op_str(f, 0);
      uint64_t offset = 0;

      if (!kind || strcmp(kind, "air.record_field"))
         continue;   /* a base class: Metal lists it no more than we do */
      if (out->member_count == ARRAY_SIZE(out->members))
         return false;
      struct rwa_signature_member *m = &out->members[out->member_count++];
      op_uint(f, 1, &offset);
      m->offset = (unsigned)offset;
      m->data_type = data_type(op_node(f, 3));
      if (!fits(m->name, sizeof(m->name), op_str(f, 4)))
         return false;
   }
   return true;
}

int
rwa_module_signature(const void *bitcode, size_t size, const char *entry,
                     struct rwa_signature *out, char *why, size_t why_size)
{
   if (!out || !bitcode || size < 4) {
      snprintf(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   memset(out, 0, sizeof(*out));

   void *mem_ctx = ralloc_context(NULL);
   const char *error = NULL;
   const struct air_module *m = mem_ctx ? air_module_read(mem_ctx, bitcode, size, &error) : NULL;
   const struct air_md *info = NULL;
   int result = -1;

   if (!m) {
      snprintf(why, why_size, "%s", error ? error : "out of memory reading a module");
      goto done;
   }
   for (unsigned i = 0; i < m->num_named_md && !info; i++) {
      if (strcmp(m->named_md[i].name, "air.visible"))
         continue;
      for (unsigned k = 0; k < m->named_md[i].num_ops && !info; k++) {
         const struct air_md *f = m->named_md[i].ops[k];
         if (!f || f->kind != AIR_MD_NODE || !f->num_ops)
            continue;
         const struct air_value *v =
            f->ops[0] && f->ops[0]->kind == AIR_MD_VALUE ? f->ops[0]->value : NULL;
         /* a library's module holds one function; the name is only asked where it has more */
         if (m->named_md[i].num_ops > 1 && entry && (!v || !v->name || strcmp(v->name, entry)))
            continue;
         for (unsigned j = 1; j < f->num_ops; j++) {
            const char *key = op_str(op_node(f, j), 0);
            if (key && !strcmp(key, "air.stitching_info"))
               info = op_node(f, j);
         }
      }
   }
   if (!info) {
      snprintf(why, why_size, "%s is not a stitchable function", entry ? entry : "it");
      goto done;
   }
   /* a function that returns nothing has a null there, and Metal says void */
   if (info->num_ops > 1 && !info->ops[1])
      out->returns.data_type = DT_VOID;
   else if (!read_type(op_node(info, 1), &out->returns)) {
      snprintf(why, why_size, "the type %s returns is larger than this library records",
               entry ? entry : "it");
      goto done;
   }
   for (unsigned i = 2; i < info->num_ops; i++) {
      const struct air_md *a = op_node(info, i);
      const char *key = op_str(a, 0);

      if (!key || strcmp(key, "air.stitching_argument"))
         continue;
      if (out->argument_count == ARRAY_SIZE(out->arguments)) {
         snprintf(why, why_size, "more than %u arguments", (unsigned)ARRAY_SIZE(out->arguments));
         goto done;
      }
      struct rwa_signature_argument *arg = &out->arguments[out->argument_count++];
      if (!fits(arg->name, sizeof(arg->name), op_str(a, 2)) ||
          !read_type(op_node(a, 1), &arg->type)) {
         snprintf(why, why_size, "argument %u is larger than this library records",
                  out->argument_count - 1);
         goto done;
      }
   }
   result = 0;
done:
   ralloc_free(mem_ctx);
   return result;
}

/* -- a pipeline stage's bindings ----------------------------------------- */

static int
key_at(const struct air_md *n, const char *key)
{
   for (unsigned i = 0; i < (n ? n->num_ops : 0); i++) {
      const char *s = op_str(n, i);
      if (s && !strcmp(s, key))
         return (int)i;
   }
   return -1;
}

static uint64_t
key_uint(const struct air_md *n, const char *key, uint64_t otherwise)
{
   int i = key_at(n, key);
   uint64_t v;
   return i >= 0 && op_uint(n, i + 1, &v) ? v : otherwise;
}

/* "float", "half3", "packed_float3", "float3x4" as MTLDataType; DT_NONE for any other name */
static unsigned
named_type(const char *name)
{
   static const struct { const char *name; unsigned data_type; } plain[] = {
      { "float", DT_FLOAT }, { "half", DT_HALF }, { "int", 29 }, { "uint", 33 }, { "short", 37 },
      { "ushort", 41 }, { "char", 45 }, { "uchar", 49 }, { "bool", 53 }, { "long", 81 },
      { "ulong", 85 }, { "bfloat", 121 },
   };
   if (!name)
      return DT_NONE;
   if (!strncmp(name, "packed_", 7))
      name += 7;
   for (unsigned i = 0; i < ARRAY_SIZE(plain); i++) {
      size_t n = strlen(plain[i].name);
      const char *s = name + n;
      if (strncmp(name, plain[i].name, n))
         continue;
      if (!*s)
         return plain[i].data_type;
      if (s[0] < '2' || s[0] > '4')
         continue;
      if (!s[1])
         return plain[i].data_type + s[0] - '1';
      if (s[1] == 'x' && s[2] >= '2' && s[2] <= '4' && !s[3] &&
          (plain[i].data_type == DT_FLOAT || plain[i].data_type == DT_HALF))
         return (plain[i].data_type == DT_FLOAT ? DT_FLOAT2X2 : DT_HALF2X2) + (s[0] - '2') * 3 + s[2] - '2';
   }
   return DT_NONE;
}

/* "texture2d_array<half, write>" */
static void
read_texture(const char *name, struct rwa_reflect_type *t)
{
   static const struct { const char *name; unsigned type; } shapes[] = {
      { "texture1d", 0 }, { "texture1d_array", 1 }, { "texture2d", 2 }, { "texture2d_array", 3 },
      { "texture2d_ms", 4 }, { "texturecube", 5 }, { "texturecube_array", 6 }, { "texture3d", 7 },
      { "texture2d_ms_array", 8 }, { "texture_buffer", 9 },
      { "depth2d", 2 }, { "depth2d_array", 3 }, { "depth2d_ms", 4 }, { "depthcube", 5 },
      { "depthcube_array", 6 }, { "depth2d_ms_array", 8 },
   };
   const char *open = name ? strchr(name, '<') : NULL;
   size_t n = open ? (size_t)(open - name) : 0;
   char element[32] = "";

   t->data_type = DT_TEXTURE;
   t->texture_type = 2;
   for (unsigned i = 0; i < ARRAY_SIZE(shapes); i++)
      if (n && strlen(shapes[i].name) == n && !strncmp(name, shapes[i].name, n))
         t->texture_type = shapes[i].type;
   t->depth = name && !strncmp(name, "depth", 5);
   if (open) {
      size_t e = strcspn(open + 1, ",>");
      if (e < sizeof(element))
         memcpy(element, open + 1, e), element[e] = 0;
   }
   t->texture_data_type = named_type(element);
}

/* MTLBindingAccess: a sampled texture and a plain read are both 0 */
static unsigned
access_of(const struct air_md *n)
{
   return key_at(n, "air.read_write") >= 0 ? 1 : key_at(n, "air.write") >= 0 ? 2 : 0;
}

/* a metal::array<T, n>'s T: "array<texture2d<float, sample>, 4>" */
static const char *
array_element(void *ctx, const char *name)
{
   const char *end = name && !strncmp(name, "array<", 6) ? strrchr(name, ',') : NULL;
   return end ? ralloc_strndup(ctx, name + 6, end - name - 6) : name;
}

#define REFLECT_DEPTH 16   /* structs inside structs and behind pointers */

static struct rwa_reflect_type *read_struct(void *ctx, const struct air_md *sti, unsigned depth,
                                            unsigned *ids);

/* what a buffer descriptor points to, as Metal's MTLPointerType */
static void
read_pointer(void *ctx, const struct air_md *desc, unsigned depth, struct rwa_reflect_type *t)
{
   struct rwa_reflect_type *to = rzalloc(ctx, struct rwa_reflect_type);
   const struct air_md *sti = op_node(desc, key_at(desc, "air.struct_type_info") + 1);
   int named = key_at(desc, "air.arg_type_name");

   t->data_type = DT_POINTER;
   t->access = access_of(desc);
   t->size = (unsigned)key_uint(desc, "air.arg_type_size", 0);
   t->align = (unsigned)key_uint(desc, "air.arg_type_align_size", 0);
   t->is_set = key_at(desc, "air.indirect_buffer") >= 0;
   t->inner = to;
   if (key_at(desc, "air.struct_type_info") >= 0 && sti) {
      to->data_type = DT_STRUCT;
      to->inner = read_struct(ctx, sti, depth + 1, NULL);
   } else if (named >= 0) {
      to->data_type = named_type(op_str(desc, named + 1));
   }
}

/*
 * An air.struct_type_info's members: offset, size, count, type name, name, with the node of a struct
 * type in front and, in an argument buffer, a descriptor behind (or the first id, for a struct).
 * `ids`: how many ids the struct takes, which is what an array of it counts by.
 */
static struct rwa_reflect_type *
read_struct(void *ctx, const struct air_md *sti, unsigned depth, unsigned *ids)
{
   struct rwa_reflect_type *first = NULL, **last = &first;

   if (ids)
      *ids = 0;
   if (depth > REFLECT_DEPTH)
      return NULL;
   for (unsigned i = 0; i < sti->num_ops;) {
      const struct air_md *inner = NULL, *desc = NULL;
      const char *lead = op_str(sti, i), *type, *name;
      uint64_t offset, size, count, id = 0, span = 1;
      unsigned inner_ids = 0;

      if (lead && !strcmp(lead, "air.struct_type_info")) {
         inner = op_node(sti, i + 1);
         i += 2;
      }
      type = op_str(sti, i + 3);
      name = op_str(sti, i + 4);
      if (!op_uint(sti, i, &offset) || !op_uint(sti, i + 1, &size) || !op_uint(sti, i + 2, &count) ||
          !type || !name)
         break;   /* no layout known here; what was read before it stands */
      i += 5;
      if (op_str(sti, i) && !strcmp(op_str(sti, i), "air.indirect_argument")) {
         desc = op_node(sti, i + 1);
         int at = key_at(desc, "air.location_index");
         if (desc && at >= 0) {
            op_uint(desc, at + 1, &id);
            op_uint(desc, at + 2, &span);
         } else if (!desc) {
            op_uint(sti, i + 1, &id);
         }
         i += 2;
      }

      struct rwa_reflect_type *m = rzalloc(ctx, struct rwa_reflect_type), *t = m;
      m->name = ralloc_strdup(ctx, name);
      m->offset = (unsigned)offset;
      m->id = (unsigned)id;
      *last = m;
      last = (struct rwa_reflect_type **)&m->next;

      bool buffer = key_at(desc, "air.buffer") >= 0 || key_at(desc, "air.indirect_buffer") >= 0;
      bool texture = key_at(desc, "air.texture") >= 0;
      bool resource = buffer || texture || key_at(desc, "air.sampler") >= 0;
      bool spans = resource && !strncmp(type, "array<", 6);   /* a metal::array: one member, several ids */

      if (count || spans) {
         m->data_type = DT_ARRAY;
         m->count = (unsigned)(count ? count : span);
         m->stride = resource ? 0 : (unsigned)size;   /* what Metal says for one of resources */
         m->inner = t = rzalloc(ctx, struct rwa_reflect_type);
      }
      if (buffer) {
         read_pointer(ctx, desc, depth, t);
      } else if (texture) {
         read_texture(array_element(ctx, type), t);
         t->access = access_of(desc);
      } else if (resource) {
         t->data_type = DT_SAMPLER;
      } else if (inner) {
         t->data_type = DT_STRUCT;
         t->inner = read_struct(ctx, inner, depth + 1, &inner_ids);
      } else {
         t->data_type = named_type(type);
      }
      bool in_set = desc || inner_ids;
      if (t != m)
         m->id_stride = inner ? inner_ids : in_set ? 1 : 0;
      if (ids && in_set) {
         unsigned each = inner ? inner_ids : 1;
         *ids = MAX2(*ids, m->id + each * (t != m ? m->count : 1));
      }
   }
   return first;
}

static bool
read_binding(void *ctx, const struct air_md *in, struct rwa_reflect_binding *b)
{
   int at = key_at(in, "air.location_index"), name = key_at(in, "air.arg_name");
   int type = key_at(in, "air.arg_type_name");
   uint64_t index = 0, span = 1;

   if (at < 0 || !op_uint(in, at + 1, &index))
      return false;
   op_uint(in, at + 2, &span);

   struct rwa_reflect_type *t = rzalloc(ctx, struct rwa_reflect_type);
   if (key_at(in, "air.buffer") >= 0 || key_at(in, "air.indirect_buffer") >= 0) {
      b->kind = key_uint(in, "air.address_space", 1) == 3 ? 1 : 0;
      read_pointer(ctx, in, 0, t);
   } else if (key_at(in, "air.texture") >= 0) {
      b->kind = 2;
      read_texture(type >= 0 ? array_element(ctx, op_str(in, type + 1)) : NULL, t);
      t->access = access_of(in);
   } else if (key_at(in, "air.sampler") >= 0) {
      b->kind = 3;
      t->data_type = DT_SAMPLER;
   } else {
      return false;   /* a stage input, or a kind of resource this library binds none of */
   }
   b->name = ralloc_strdup(ctx, name >= 0 && op_str(in, name + 1) ? op_str(in, name + 1) : "");
   b->index = (unsigned)index;
   b->array_length = (unsigned)MAX2(span, 1);
   b->access = t->access;
   b->used = key_at(in, "air.arg_unused") < 0;
   b->type = t;
   return true;
}

struct rwa_reflection *
rwa_module_reflection(const void *bitcode, size_t size, const char *entry, char *why, size_t why_size)
{
   static const char *const stages[] = { "air.vertex", "air.fragment", "air.kernel" };
   struct rwa_reflection *out = NULL;
   const struct air_md *inputs = NULL;
   const char *error = NULL;

   if (!bitcode || size < 4) {
      snprintf(why, why_size, "%zu bytes is not a shader module", size);
      return NULL;
   }
   void *mem_ctx = ralloc_context(NULL);
   const struct air_module *m = mem_ctx ? air_module_read(mem_ctx, bitcode, size, &error) : NULL;
   if (!m) {
      snprintf(why, why_size, "%s", error ? error : "out of memory reading a module");
      goto done;
   }
   for (unsigned i = 0; i < m->num_named_md && !inputs; i++)
      for (unsigned k = 0; k < ARRAY_SIZE(stages); k++)
         if (!strcmp(m->named_md[i].name, stages[k]) && m->named_md[i].num_ops)
            inputs = op_node(m->named_md[i].ops[0], 2);
   if (!inputs) {
      snprintf(why, why_size, "%s is not a vertex, fragment or kernel function", entry ? entry : "it");
      goto done;
   }
   out = rzalloc(NULL, struct rwa_reflection);
   out->bindings = rzalloc_array(out, struct rwa_reflect_binding, MAX2(inputs->num_ops, 1));
   for (unsigned i = 0; i < inputs->num_ops; i++) {
      const struct air_md *in = op_node(inputs, i);
      /* gated by a function constant nobody gave: this library takes those as false, and
       * specialising leaves no such key behind */
      if (in && key_at(in, "air.function_constant") < 0 &&
          read_binding(out, in, &out->bindings[out->binding_count]))
         out->binding_count++;
   }
done:
   ralloc_free(mem_ctx);
   return out;
}

void
rwa_reflection_free(struct rwa_reflection *r)
{
   ralloc_free(r);
}
