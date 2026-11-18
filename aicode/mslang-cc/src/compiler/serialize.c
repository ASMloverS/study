// .msc 编解码实现（T025，21 §7）：端序固定小端；文本借用经"记录回填"集中到池
#include "compiler/serialize.h"

#include <stdlib.h>
#include <string.h>

// 池上限（防御损坏输入的荒谬分配）：256MB
#define MS_MSC_MAX_POOL (256u * 1024u * 1024u)

// ---- 编码面：增长缓冲 ----

typedef struct MsEncoder {
  ms_u8* buf;
  size_t len, cap;
  bool oom;
} MsEncoder;

static void encEnsure(MsEncoder* e, size_t extra) {
  if (e->oom || e->len + extra <= e->cap) {
    return;
  }
  size_t cap = e->cap == 0 ? 256 : e->cap;
  while (cap < e->len + extra) {
    cap *= 2;
  }
  ms_u8* grown = (ms_u8*)realloc(e->buf, cap);
  if (grown == NULL) {
    e->oom = true;
    return;
  }
  e->buf = grown;
  e->cap = cap;
}

static void encU8(MsEncoder* e, ms_u8 v) {
  encEnsure(e, 1);
  if (!e->oom) {
    e->buf[e->len++] = v;
  }
}

static void encU16(MsEncoder* e, ms_u32 v) {
  encU8(e, (ms_u8)(v & 0xFF));
  encU8(e, (ms_u8)(v >> 8));
}

static void encU32(MsEncoder* e, ms_u32 v) {
  encU16(e, v & 0xFFFF);
  encU16(e, v >> 16);
}

static void encU64(MsEncoder* e, ms_u64 v) {
  encU32(e, (ms_u32)(v & 0xFFFFFFFFULL));
  encU32(e, (ms_u32)(v >> 32));
}

static void encI32(MsEncoder* e, int32_t v) { encU32(e, (ms_u32)v); }

static void encBytes(MsEncoder* e, const void* p, size_t n) {
  encEnsure(e, n);
  if (!e->oom && n > 0) {
    memcpy(e->buf + e->len, p, n);
    e->len += n;
  }
}

// 文本段：u32 长度 + 字节（NULL 按长度 0 处理）
static void encText(MsEncoder* e, const char* p, int32_t len) {
  if (p == NULL) {
    len = 0;
  }
  encU32(e, (ms_u32)len);
  encBytes(e, p, (size_t)len);
}

static void encChunk(MsEncoder* e, const Chunk* c) {
  encText(e, c->name, c->nameLen);
  encText(e, c->file, c->fileLen);
  encU8(e, c->flags);
  encI32(e, c->nUpvalues);
  encU16(e, c->nIcSlots);
  encI32(e, c->localCount);
  encI32(e, c->paramCount);
  encI32(e, c->defaultParamCount);
  encU8(e, c->hasRest ? 1 : 0);
  encI32(e, c->constsLen);
  for (int32_t i = 0; i < c->constsLen; i++) {
    const ConstEntry* k = &c->consts[i];
    encU8(e, (ms_u8)k->kind);
    switch (k->kind) {
      case CONST_NIL:
        break;
      case CONST_BOOL:
        encU8(e, k->as.b ? 1 : 0);
        break;
      case CONST_INT: {
        ms_u64 bits = 0;
        memcpy(&bits, &k->as.i, sizeof(bits));
        encU64(e, bits);
        break;
      }
      case CONST_FLOAT: {
        ms_u64 bits = 0;
        memcpy(&bits, &k->as.f, sizeof(bits));
        encU64(e, bits);
        break;
      }
      case CONST_RUNE:
        encU32(e, k->as.cp);
        break;
      case CONST_BIGINT:
      case CONST_STRING:
      case CONST_RAWSTRING:
        encText(e, k->as.text.start, k->as.text.len);
        break;
      case CONST_INTERP:
        encI32(e, k->as.interp.count);
        for (int32_t s = 0; s < k->as.interp.count; s++) {
          const InterpSeg* seg = &k->as.interp.segs[s];
          encU8(e, seg->isExpr ? 1 : 0);
          encText(e, seg->start, seg->len);  // expr 段恒 {NULL,0}（compiler.c tryStringConst）
        }
        break;
      case CONST_PROTO:
        encChunk(e, k->as.proto);
        break;
    }
  }
  for (int32_t i = 0; i < c->paramCount; i++) {
    encText(e, c->params[i].name, c->params[i].len);
  }
  encI32(e, c->codeLen);
  encBytes(e, c->code, (size_t)c->codeLen);
  encI32(e, c->linesLen);
  for (int32_t i = 0; i < c->linesLen; i++) {
    encI32(e, c->lines[i].offset);
    encI32(e, c->lines[i].line);
  }
  for (int32_t i = 0; i < c->nUpvalues; i++) {
    encU8(e, c->upvalDescs[i].isLocal);
    encU8(e, c->upvalDescs[i].index);
  }
}

char* msSerializeChunk(const Chunk* c, ms_u64 srcFingerprint, size_t* outLen) {
  MsEncoder e = {NULL, 0, 0, false};
  encBytes(&e, MS_MSC_MAGIC, MS_MSC_MAGIC_LEN);
  encU32(&e, MS_COMPILER_VERSION);
  encU64(&e, srcFingerprint);
  encU16(&e, 0);  // 文件级 flags 保留（21 §7）
  encChunk(&e, c);
  if (e.oom) {
    free(e.buf);
    return NULL;
  }
  *outLen = e.len;
  return (char*)e.buf;
}

// ---- 解码面：单遍行走 + 文本回填表（池一次分配，指针事后回填） ----

typedef struct MsTextFixup {
  const char** target;  // 指向 chunk 内借用文本字段
  const ms_u8* src;     // 输入缓冲内文本起点（稳定）
  ms_u32 len;
} MsTextFixup;

typedef struct MsDecoder {
  const ms_u8 *p, *end;
  bool ok;
  MsTextFixup* fixups;
  int32_t fixupCount, fixupCap;
  ms_u64 poolBytes;  // Σ(len + 1)（每文本 NUL 终止）
} MsDecoder;

static void decFail(MsDecoder* d) { d->ok = false; }

static ms_u8 decU8(MsDecoder* d) {
  if (!d->ok || d->end - d->p < 1) {
    decFail(d);
    return 0;
  }
  return *d->p++;
}

static ms_u32 decU16(MsDecoder* d) {
  ms_u32 lo = decU8(d);
  ms_u32 hi = decU8(d);
  return lo | hi << 8;
}

static ms_u32 decU32(MsDecoder* d) {
  ms_u32 lo = decU16(d);
  ms_u32 hi = decU16(d);
  return lo | hi << 16;
}

static ms_u64 decU64(MsDecoder* d) {
  ms_u64 lo = decU32(d);
  ms_u64 hi = decU32(d);
  return lo | hi << 32;
}

static int32_t decI32(MsDecoder* d) { return (int32_t)decU32(d); }

static bool decBytes(MsDecoder* d, void* dst, size_t n) {
  if (!d->ok || (size_t)(d->end - d->p) < n) {
    decFail(d);
    return false;
  }
  if (n > 0) {
    memcpy(dst, d->p, n);
  }
  d->p += n;
  return true;
}

// 文本：u32 长度 + 字节；记录回填项（真实指针由收尾统一写入 *target）
static void decText(MsDecoder* d, const char** target, int32_t* lenOut) {
  *target = NULL;
  *lenOut = 0;
  ms_u32 n = decU32(d);
  if (!d->ok || (size_t)n > (size_t)(d->end - d->p)) {
    decFail(d);
    return;
  }
  if (d->poolBytes + n + 1 > MS_MSC_MAX_POOL) {
    decFail(d);
    return;
  }
  MsTextFixup f = {target, d->p, n};
  MS_ARRAY_PUSH(d->fixups, d->fixupCount, d->fixupCap, f);
  d->poolBytes += n + 1;
  d->p += n;
  *lenOut = (int32_t)n;
}

// INTERP 字面段：chunk 持有深拷贝（chunkFree 按段释放——纪律同 compiler tryStringConst）
static void decOwnedText(MsDecoder* d, const char** out, int32_t* lenOut) {
  *out = NULL;
  *lenOut = 0;
  ms_u32 n = decU32(d);
  if (!d->ok || (size_t)n > (size_t)(d->end - d->p)) {
    decFail(d);
    return;
  }
  if (n > 0) {
    char* own = (char*)malloc((size_t)n + 1);
    if (own == NULL) {
      decFail(d);
      return;
    }
    memcpy(own, d->p, n);
    own[n] = '\0';
    *out = own;
  }
  d->p += n;
  *lenOut = (int32_t)n;
}

// 元素数读取 + 流内上界防御（每元素至少占 1 字节流，防损坏输入的荒谬分配）
static bool decCount(MsDecoder* d, int32_t* out) {
  int32_t n = decI32(d);
  if (!d->ok || n < 0 || (size_t)n > (size_t)(d->end - d->p)) {
    decFail(d);
    return false;
  }
  *out = n;
  return true;
}

static Chunk* decChunk(MsDecoder* d) {
  if (!d->ok) {
    return NULL;
  }
  Chunk* c = (Chunk*)calloc(1, sizeof(Chunk));  // 零态：ns/strObj/strVm NULL（运行态不缓存）
  if (c == NULL) {
    decFail(d);
    return NULL;
  }
  decText(d, &c->name, &c->nameLen);
  decText(d, &c->file, &c->fileLen);
  c->flags = decU8(d);
  c->nUpvalues = decI32(d);
  c->nIcSlots = (uint16_t)decU16(d);
  c->localCount = decI32(d);
  c->paramCount = decI32(d);
  c->defaultParamCount = decI32(d);
  c->hasRest = decU8(d) != 0;
  int32_t constsLen = 0;
  if (decCount(d, &constsLen)) {
    c->consts = constsLen > 0 ? (ConstEntry*)calloc((size_t)constsLen, sizeof(ConstEntry)) : NULL;
    if (constsLen > 0 && c->consts == NULL) {
      decFail(d);
    } else {
      c->constsLen = c->constsCap = constsLen;
      for (int32_t i = 0; d->ok && i < constsLen; i++) {
        ConstEntry* k = &c->consts[i];
        ms_u8 kind = decU8(d);
        if (kind > CONST_PROTO) {  // 枚举界外 = 损坏
          decFail(d);
          break;
        }
        k->kind = (ConstKind)kind;
        switch (k->kind) {
          case CONST_NIL:
            break;
          case CONST_BOOL:
            k->as.b = decU8(d) != 0;
            break;
          case CONST_INT: {
            ms_u64 bits = decU64(d);
            memcpy(&k->as.i, &bits, sizeof(k->as.i));
            break;
          }
          case CONST_FLOAT: {
            ms_u64 bits = decU64(d);
            memcpy(&k->as.f, &bits, sizeof(k->as.f));
            break;
          }
          case CONST_RUNE:
            k->as.cp = decU32(d);
            break;
          case CONST_BIGINT:
          case CONST_STRING:
          case CONST_RAWSTRING:
            decText(d, &k->as.text.start, &k->as.text.len);
            break;
          case CONST_INTERP: {
            int32_t count = 0;
            if (!decCount(d, &count)) {
              break;
            }
            InterpSeg* segs =
                count > 0 ? (InterpSeg*)calloc((size_t)count, sizeof(InterpSeg)) : NULL;
            if (count > 0 && segs == NULL) {
              decFail(d);
              break;
            }
            k->as.interp.segs = segs;  // 先落结构（失败路径 chunkFree 可释放）
            k->as.interp.count = count;
            for (int32_t s = 0; d->ok && s < count; s++) {
              segs[s].isExpr = decU8(d) != 0;
              if (segs[s].isExpr) {  // expr 段恒 {NULL,0}（不变量；带载荷视为损坏）
                if (decU32(d) != 0) {
                  decFail(d);
                }
              } else {
                decOwnedText(d, &segs[s].start, &segs[s].len);  // 字面段 chunk 持有深拷贝
              }
            }
            break;
          }
          case CONST_PROTO:
            k->as.proto = decChunk(d);
            break;
        }
      }
    }
  }
  if (d->ok && c->paramCount > 0) {
    if ((size_t)c->paramCount <= (size_t)(d->end - d->p)) {
      c->params = (MsParamName*)calloc((size_t)c->paramCount, sizeof(MsParamName));
      if (c->params == NULL) {
        decFail(d);
      } else {
        for (int32_t i = 0; d->ok && i < c->paramCount; i++) {
          decText(d, &c->params[i].name, &c->params[i].len);
        }
      }
    } else {
      decFail(d);
    }
  } else if (d->ok && c->paramCount < 0) {
    decFail(d);
  }
  int32_t codeLen = 0;
  if (decCount(d, &codeLen)) {
    c->code = codeLen > 0 ? (ms_u8*)malloc((size_t)codeLen) : NULL;
    if (codeLen > 0 && c->code == NULL) {
      decFail(d);
    } else if (decBytes(d, c->code, (size_t)codeLen)) {
      c->codeLen = c->codeCap = codeLen;
    }
  }
  int32_t linesLen = 0;
  if (decCount(d, &linesLen)) {
    c->lines = linesLen > 0 ? (SourceRun*)calloc((size_t)linesLen, sizeof(SourceRun)) : NULL;
    if (linesLen > 0 && c->lines == NULL) {
      decFail(d);
    } else {
      c->linesLen = c->linesCap = linesLen;
      for (int32_t i = 0; d->ok && i < linesLen; i++) {
        c->lines[i].offset = decI32(d);
        c->lines[i].line = decI32(d);
      }
    }
  }
  if (d->ok && c->nUpvalues > 0) {
    if ((size_t)c->nUpvalues <= (size_t)(d->end - d->p)) {
      c->upvalDescs = (MsUpvalDesc*)calloc((size_t)c->nUpvalues, sizeof(MsUpvalDesc));
      if (c->upvalDescs == NULL) {
        decFail(d);
      } else {
        for (int32_t i = 0; d->ok && i < c->nUpvalues; i++) {
          c->upvalDescs[i].isLocal = decU8(d);
          c->upvalDescs[i].index = decU8(d);
        }
      }
    } else {
      decFail(d);
    }
  } else if (d->ok && c->nUpvalues < 0) {
    decFail(d);
  }
  if (!d->ok) {
    chunkFree(c);  // 递归释放半成品 PROTO/INTERP（字段先落结构纪律保证可释放）
    free(c);
    return NULL;
  }
  return c;
}

bool msDeserializeChunk(const char* buf, size_t len, ms_u64 srcFingerprint, MsDeSerialized* out) {
  out->chunk = NULL;
  out->textPool = NULL;
  const ms_u8* base = (const ms_u8*)buf;
  MsDecoder d = {base, base + len, true, NULL, 0, 0, 0};
  if (len < MS_MSC_MAGIC_LEN + 4 + 8 + 2 || memcmp(buf, MS_MSC_MAGIC, MS_MSC_MAGIC_LEN) != 0) {
    return false;
  }
  d.p = base + MS_MSC_MAGIC_LEN;
  if (decU32(&d) != MS_COMPILER_VERSION) {
    free(d.fixups);
    return false;
  }
  if (decU64(&d) != srcFingerprint) {
    free(d.fixups);
    return false;
  }
  decU16(&d);  // 文件级 flags 保留位（读掉即可）
  Chunk* c = decChunk(&d);
  if (!d.ok || c == NULL || d.p != d.end) {  // 结构失败或尾部不齐平（拼接垃圾）
    free(d.fixups);
    return false;
  }
  char* pool = (char*)malloc(d.poolBytes > 0 ? (size_t)d.poolBytes : 1);
  if (pool == NULL) {
    chunkFree(c);
    free(c);
    free(d.fixups);
    return false;
  }
  size_t off = 0;
  for (int32_t i = 0; i < d.fixupCount; i++) {
    const MsTextFixup* f = &d.fixups[i];
    memcpy(pool + off, f->src, f->len);
    pool[off + f->len] = '\0';
    *f->target = pool + off;
    off += f->len + 1;
  }
  free(d.fixups);
  out->chunk = c;
  out->textPool = pool;
  return true;
}
