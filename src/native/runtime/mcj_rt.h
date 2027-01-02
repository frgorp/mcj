#pragma once

// mcj AOT Native JVM Runtime (C++20)
// Shared ABI between generated AOT C++ translation units and precompiled libmcj_rt.a.

// GC mode ABI:
//   MCJ_GC_MODE == 1 (default): stop-the-world conservative mark-sweep GC ("stw")
//   MCJ_GC_MODE == 0          : no-GC lock-free TLAB + slab block allocator ("none")
#ifndef MCJ_GC_MODE
#define MCJ_GC_MODE 1
#endif

#include <atomic>
#ifndef MCJ_RT_NO_CMATH
#include <cmath>
#endif
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// Forward declarations
struct McjObj;
struct McjClassInfo;
struct McjMonitor;
struct McjClass;
struct McjString;
struct McjStringBuilder;
struct McjStringBuffer;
struct McjThrowable;
struct McjArrayBase;
template <typename T> struct McjPrimArray;
struct McjObjArray;

// ---------------------------------------------------------------------------
// 1. Operand stack / local slot (8-byte union matching JVMS slot model)
// ---------------------------------------------------------------------------
union McjSlot {
    int64_t j = 0;
    int32_t i;
    float f;
    double d;
    McjObj* r;
};
static_assert(sizeof(McjSlot) == 8, "McjSlot must be exactly 8 bytes");

// Generic MethodHandle / reflection trampoline signature
using McjTrampolineFn = McjSlot (*)(McjObj* self, const McjSlot* args, int32_t argc);

// ---------------------------------------------------------------------------
// 2. Class & Reflection Metadata (McjClassInfo)
// ---------------------------------------------------------------------------
enum McjClassFlags : uint32_t {
    MCJ_ACC_PUBLIC      = 0x0001,
    MCJ_ACC_PRIVATE     = 0x0002,
    MCJ_ACC_PROTECTED   = 0x0004,
    MCJ_ACC_STATIC      = 0x0008,
    MCJ_ACC_FINAL       = 0x0010,
    MCJ_ACC_SUPER       = 0x0020,
    MCJ_ACC_VOLATILE    = 0x0040,
    MCJ_ACC_TRANSIENT   = 0x0080,
    MCJ_ACC_NATIVE      = 0x0100,
    MCJ_ACC_INTERFACE   = 0x0200,
    MCJ_ACC_ABSTRACT    = 0x0400,
    MCJ_ACC_SYNTHETIC   = 0x1000,
    MCJ_ACC_ANNOTATION  = 0x2000,
    MCJ_ACC_ENUM        = 0x4000,
    MCJ_CLS_PRIMITIVE   = 0x10000,
    MCJ_CLS_ARRAY       = 0x20000,
    MCJ_CLS_CLONEABLE   = 0x40000,
};

// Primitive kind codes (0 = reference, 1..9 = primitives / void)
enum McjPrimKind : uint8_t {
    MCJ_PRIM_REF    = 0,
    MCJ_PRIM_BOOL   = 1, // Z
    MCJ_PRIM_BYTE   = 2, // B
    MCJ_PRIM_CHAR   = 3, // C
    MCJ_PRIM_SHORT  = 4, // S
    MCJ_PRIM_INT    = 5, // I
    MCJ_PRIM_LONG   = 6, // J
    MCJ_PRIM_FLOAT  = 7, // F
    MCJ_PRIM_DOUBLE = 8, // D
    MCJ_PRIM_VOID   = 9, // V
};

// Builtin method flags used in mcj_rt_builtins.def
enum McjBuiltinMethodFlags : uint32_t {
    MCJ_BM_STATIC  = 1u,
    MCJ_BM_CTOR    = 2u,
    MCJ_BM_VIRTUAL = 4u,
};

// Reserved builtin cls_ids in [1..999]; user classes start at >= 1000.
enum McjBuiltinCid : int32_t {
    MCJ_CID_OBJECT = 1,
    MCJ_CID_CLASS = 2,
    MCJ_CID_STRING = 3,
    MCJ_CID_STRINGBUILDER = 4,
    MCJ_CID_STRINGBUFFER = 5,
    MCJ_CID_ENUM = 6,
    MCJ_CID_CHARSEQUENCE = 7,
    MCJ_CID_COMPARABLE = 8,
    MCJ_CID_CLONEABLE = 9,
    MCJ_CID_SERIALIZABLE = 10,
    MCJ_CID_ITERABLE = 11,
    MCJ_CID_RUNNABLE = 12,
    MCJ_CID_AUTOCLOSEABLE = 13,
    MCJ_CID_CLOSEABLE = 14,
    MCJ_CID_APPENDABLE = 15,
    MCJ_CID_FLUSHABLE = 16,
    MCJ_CID_NUMBER = 17,

    // Primitives (20..28)
    MCJ_CID_PRIM_Z = 20,
    MCJ_CID_PRIM_B = 21,
    MCJ_CID_PRIM_C = 22,
    MCJ_CID_PRIM_S = 23,
    MCJ_CID_PRIM_I = 24,
    MCJ_CID_PRIM_J = 25,
    MCJ_CID_PRIM_F = 26,
    MCJ_CID_PRIM_D = 27,
    MCJ_CID_PRIM_V = 28,

    // Boxed primitives (30..37)
    MCJ_CID_BOOLEAN = 30,
    MCJ_CID_BYTE = 31,
    MCJ_CID_CHARACTER = 32,
    MCJ_CID_SHORT = 33,
    MCJ_CID_INTEGER = 34,
    MCJ_CID_LONG = 35,
    MCJ_CID_FLOAT = 36,
    MCJ_CID_DOUBLE = 37,
    MCJ_CID_VOID = 38,

    // Primitive arrays + core reference arrays (40..50)
    MCJ_CID_ARR_Z = 40,
    MCJ_CID_ARR_B = 41,
    MCJ_CID_ARR_C = 42,
    MCJ_CID_ARR_S = 43,
    MCJ_CID_ARR_I = 44,
    MCJ_CID_ARR_J = 45,
    MCJ_CID_ARR_F = 46,
    MCJ_CID_ARR_D = 47,
    MCJ_CID_ARR_OBJECT = 48,
    MCJ_CID_ARR_STRING = 49,

    // Throwable / Error / Exception hierarchy (100..199)
    MCJ_CID_THROWABLE = 100,
    MCJ_CID_ERROR = 101,
    MCJ_CID_ASSERTION_ERROR = 102,
    MCJ_CID_VIRTUAL_MACHINE_ERROR = 103,
    MCJ_CID_STACK_OVERFLOW_ERROR = 104,
    MCJ_CID_OUT_OF_MEMORY_ERROR = 105,
    MCJ_CID_LINKAGE_ERROR = 106,
    MCJ_CID_NO_CLASS_DEF_FOUND_ERROR = 107,
    MCJ_CID_INCOMPATIBLE_CLASS_CHANGE_ERROR = 108,
    MCJ_CID_NO_SUCH_METHOD_ERROR = 109,
    MCJ_CID_NO_SUCH_FIELD_ERROR = 110,
    MCJ_CID_ABSTRACT_METHOD_ERROR = 111,
    MCJ_CID_EXCEPTION_IN_INITIALIZER_ERROR = 112,
    MCJ_CID_UNSATISFIED_LINK_ERROR = 113,
    MCJ_CID_VERIFY_ERROR = 114,
    MCJ_CID_BOOTSTRAP_METHOD_ERROR = 115,
    MCJ_CID_CLASS_FORMAT_ERROR = 116,
    MCJ_CID_ILLEGAL_ACCESS_ERROR = 117,
    MCJ_CID_INSTANTIATION_ERROR = 118,

    MCJ_CID_EXCEPTION = 130,
    MCJ_CID_RUNTIME_EXCEPTION = 131,
    MCJ_CID_NULL_POINTER_EXCEPTION = 132,
    MCJ_CID_ARITHMETIC_EXCEPTION = 133,
    MCJ_CID_CLASS_CAST_EXCEPTION = 134,
    MCJ_CID_INDEX_OUT_OF_BOUNDS_EXCEPTION = 135,
    MCJ_CID_ARRAY_INDEX_OUT_OF_BOUNDS_EXCEPTION = 136,
    MCJ_CID_STRING_INDEX_OUT_OF_BOUNDS_EXCEPTION = 137,
    MCJ_CID_ARRAY_STORE_EXCEPTION = 138,
    MCJ_CID_NEGATIVE_ARRAY_SIZE_EXCEPTION = 139,
    MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION = 140,
    MCJ_CID_NUMBER_FORMAT_EXCEPTION = 141,
    MCJ_CID_ILLEGAL_STATE_EXCEPTION = 142,
    MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION = 143,
    MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION = 144,
    MCJ_CID_NO_SUCH_ELEMENT_EXCEPTION = 145,
    MCJ_CID_SECURITY_EXCEPTION = 146,
    MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION = 147,
    MCJ_CID_PATTERN_SYNTAX_EXCEPTION = 148,
    MCJ_CID_BUFFER_OVERFLOW_EXCEPTION = 149,
    MCJ_CID_BUFFER_UNDERFLOW_EXCEPTION = 150,
    MCJ_CID_READ_ONLY_BUFFER_EXCEPTION = 151,
    MCJ_CID_COMPLETION_EXCEPTION = 152,
    MCJ_CID_ILLEGAL_CHARSET_NAME_EXCEPTION = 153,
    MCJ_CID_UNSUPPORTED_CHARSET_EXCEPTION = 154,

    MCJ_CID_INTERRUPTED_EXCEPTION = 160,
    MCJ_CID_CLONE_NOT_SUPPORTED_EXCEPTION = 161,
    MCJ_CID_IO_EXCEPTION = 162,
    MCJ_CID_FILE_NOT_FOUND_EXCEPTION = 163,
    MCJ_CID_EOF_EXCEPTION = 164,
    MCJ_CID_UNSUPPORTED_ENCODING_EXCEPTION = 165,
    MCJ_CID_ZIP_EXCEPTION = 166,
    MCJ_CID_DATA_FORMAT_EXCEPTION = 167,
    MCJ_CID_REFLECTIVE_OPERATION_EXCEPTION = 170,
    MCJ_CID_CLASS_NOT_FOUND_EXCEPTION = 171,
    MCJ_CID_NO_SUCH_METHOD_EXCEPTION = 172,
    MCJ_CID_NO_SUCH_FIELD_EXCEPTION = 173,
    MCJ_CID_ILLEGAL_ACCESS_EXCEPTION = 174,
    MCJ_CID_INSTANTIATION_EXCEPTION = 175,
    MCJ_CID_INVOCATION_TARGET_EXCEPTION = 176,
    MCJ_CID_EXECUTION_EXCEPTION = 177,
    MCJ_CID_TIMEOUT_EXCEPTION = 178,
    MCJ_CID_NO_SUCH_FILE_EXCEPTION = 179,

    // Core lang/util/io/nio/concurrent/math/zip/reflect (200..499)
    MCJ_CID_STACK_TRACE_ELEMENT = 200,
    MCJ_CID_SYSTEM = 201,
    MCJ_CID_RUNTIME = 202,
    MCJ_CID_MATH = 203,
    MCJ_CID_STRICT_MATH = 204,
    MCJ_CID_THREAD = 205,
    MCJ_CID_THREAD_LOCAL = 206,
    MCJ_CID_CLASS_LOADER = 207,
    MCJ_CID_RECORD = 208,
    MCJ_CID_OBJECT_METHODS = 209,

    // Collections & util
    MCJ_CID_COLLECTION = 220,
    MCJ_CID_LIST = 221,
    MCJ_CID_SET = 222,
    MCJ_CID_SORTED_SET = 223,
    MCJ_CID_NAVIGABLE_SET = 224,
    MCJ_CID_QUEUE = 225,
    MCJ_CID_DEQUE = 226,
    MCJ_CID_MAP = 227,
    MCJ_CID_SORTED_MAP = 228,
    MCJ_CID_NAVIGABLE_MAP = 229,
    MCJ_CID_MAP_ENTRY = 230,
    MCJ_CID_ITERATOR = 231,
    MCJ_CID_LIST_ITERATOR = 232,
    MCJ_CID_COMPARATOR = 233,
    MCJ_CID_RANDOM_ACCESS = 234,

    MCJ_CID_ARRAYLIST = 240,
    MCJ_CID_LINKEDLIST = 241,
    MCJ_CID_ARRAYDEQUE = 242,
    MCJ_CID_VECTOR = 243,
    MCJ_CID_STACK = 244,
    MCJ_CID_PRIORITYQUEUE = 245,
    MCJ_CID_HASHMAP = 246,
    MCJ_CID_LINKEDHASHMAP = 247,
    MCJ_CID_TREEMAP = 248,
    MCJ_CID_HASHTABLE = 249,
    MCJ_CID_PROPERTIES = 250,
    MCJ_CID_IDENTITYHASHMAP = 251,
    MCJ_CID_WEAKHASHMAP = 252,
    MCJ_CID_HASHSET = 253,
    MCJ_CID_LINKEDHASHSET = 254,
    MCJ_CID_TREESET = 255,
    MCJ_CID_MAP_SIMPLE_ENTRY = 256,
    MCJ_CID_COLLECTIONS = 257,
    MCJ_CID_ARRAYS = 258,
    MCJ_CID_OBJECTS = 259,
    MCJ_CID_OPTIONAL = 260,
    MCJ_CID_OPTIONAL_INT = 261,
    MCJ_CID_OPTIONAL_LONG = 262,
    MCJ_CID_OPTIONAL_DOUBLE = 263,
    MCJ_CID_RANDOM = 264,
    MCJ_CID_BITSET = 265,
    MCJ_CID_STRING_TOKENIZER = 266,
    MCJ_CID_STRING_JOINER = 267,
    MCJ_CID_UUID = 268,
    MCJ_CID_BASE64 = 269,
    MCJ_CID_BASE64_ENCODER = 270,
    MCJ_CID_BASE64_DECODER = 271,
    MCJ_CID_PATTERN = 272,
    MCJ_CID_MATCHER = 273,
    MCJ_CID_SCANNER = 274,
    MCJ_CID_DATE = 275,
    MCJ_CID_LOCALE = 276,
    MCJ_CID_UNMODIFIABLE_LIST = 277,
    MCJ_CID_UNMODIFIABLE_SET = 278,
    MCJ_CID_UNMODIFIABLE_MAP = 279,
    MCJ_CID_SYNC_LIST = 280,
    MCJ_CID_SYNC_SET = 281,
    MCJ_CID_SYNC_MAP = 282,
    MCJ_CID_EMPTY_ITERATOR = 283,

    // java.util.function interfaces
    MCJ_CID_FUNCTION = 290,
    MCJ_CID_BIFUNCTION = 291,
    MCJ_CID_PREDICATE = 292,
    MCJ_CID_CONSUMER = 293,
    MCJ_CID_BICONSUMER = 294,
    MCJ_CID_SUPPLIER = 295,
    MCJ_CID_UNARY_OPERATOR = 296,
    MCJ_CID_BINARY_OPERATOR = 297,
    MCJ_CID_INT_SUPPLIER = 298,
    MCJ_CID_INT_FUNCTION = 299,

    // I/O & NIO
    MCJ_CID_INPUTSTREAM = 310,
    MCJ_CID_OUTPUTSTREAM = 311,
    MCJ_CID_BYTEARRAY_INPUTSTREAM = 312,
    MCJ_CID_BYTEARRAY_OUTPUTSTREAM = 313,
    MCJ_CID_FILE_INPUTSTREAM = 314,
    MCJ_CID_FILE_OUTPUTSTREAM = 315,
    MCJ_CID_FILTER_INPUTSTREAM = 316,
    MCJ_CID_FILTER_OUTPUTSTREAM = 317,
    MCJ_CID_BUFFERED_INPUTSTREAM = 318,
    MCJ_CID_BUFFERED_OUTPUTSTREAM = 319,
    MCJ_CID_DATA_INPUTSTREAM = 320,
    MCJ_CID_DATA_OUTPUTSTREAM = 321,
    MCJ_CID_PRINTSTREAM = 322,
    MCJ_CID_READER = 323,
    MCJ_CID_WRITER = 324,
    MCJ_CID_INPUTSTREAM_READER = 325,
    MCJ_CID_OUTPUTSTREAM_WRITER = 326,
    MCJ_CID_BUFFERED_READER = 327,
    MCJ_CID_BUFFERED_WRITER = 328,
    MCJ_CID_STRING_READER = 329,
    MCJ_CID_STRING_WRITER = 330,
    MCJ_CID_FILE_READER = 331,
    MCJ_CID_FILE_WRITER = 332,
    MCJ_CID_PRINTWRITER = 333,
    MCJ_CID_FILE = 334,

    MCJ_CID_CHARSET = 340,
    MCJ_CID_STANDARD_CHARSETS = 341,
    MCJ_CID_BYTE_ORDER = 342,
    MCJ_CID_BUFFER = 343,
    MCJ_CID_BYTE_BUFFER = 344,
    MCJ_CID_CHAR_BUFFER = 345,
    MCJ_CID_INT_BUFFER = 346,
    MCJ_CID_PATH = 347,
    MCJ_CID_PATHS = 348,
    MCJ_CID_FILES = 349,

    // Concurrency
    MCJ_CID_ATOMIC_INTEGER = 360,
    MCJ_CID_ATOMIC_LONG = 361,
    MCJ_CID_ATOMIC_BOOLEAN = 362,
    MCJ_CID_ATOMIC_REFERENCE = 363,
    MCJ_CID_REENTRANT_LOCK = 364,
    MCJ_CID_COUNT_DOWN_LATCH = 365,
    MCJ_CID_SEMAPHORE = 366,
    MCJ_CID_CONCURRENT_HASHMAP = 367,
    MCJ_CID_CONCURRENT_LINKED_QUEUE = 368,
    MCJ_CID_COPY_ON_WRITE_ARRAYLIST = 369,
    MCJ_CID_LINKED_BLOCKING_QUEUE = 370,
    MCJ_CID_TIME_UNIT = 371,
    MCJ_CID_CALLABLE = 372,
    MCJ_CID_FUTURE = 373,
    MCJ_CID_EXECUTOR_SERVICE = 374,
    MCJ_CID_EXECUTORS = 375,

    // Math & Zip
    MCJ_CID_BIG_INTEGER = 380,
    MCJ_CID_BIG_DECIMAL = 381,
    MCJ_CID_ROUNDING_MODE = 382,
    MCJ_CID_MATH_CONTEXT = 383,
    MCJ_CID_CRC32 = 384,
    MCJ_CID_ADLER32 = 385,
    MCJ_CID_DEFLATER = 386,
    MCJ_CID_INFLATER = 387,
    MCJ_CID_GZIP_OUTPUTSTREAM = 388,
    MCJ_CID_GZIP_INPUTSTREAM = 389,
    MCJ_CID_ZIP_ENTRY = 390,
    MCJ_CID_ZIP_INPUTSTREAM = 391,
    MCJ_CID_ZIP_OUTPUTSTREAM = 392,

    // Reflection & java.lang.invoke
    MCJ_CID_REFLECT_FIELD = 400,
    MCJ_CID_REFLECT_METHOD = 401,
    MCJ_CID_REFLECT_CONSTRUCTOR = 402,
    MCJ_CID_REFLECT_ARRAY = 403,
    MCJ_CID_REFLECT_MODIFIER = 404,
    MCJ_CID_METHOD_TYPE = 405,
    MCJ_CID_METHOD_HANDLE = 406,
    MCJ_CID_METHOD_HANDLES = 407,
    MCJ_CID_METHOD_HANDLES_LOOKUP = 408,

    // Additional runtime classes (Milestone 2)
    MCJ_CID_PACKAGE = 410,
    MCJ_CID_UTF_DATA_FORMAT_EXCEPTION = 411,
    MCJ_CID_OBJECT_STREAM_CLASS = 412,
    MCJ_CID_REFERENCE = 413,
    MCJ_CID_WEAK_REFERENCE = 414,
    MCJ_CID_SOFT_REFERENCE = 415,
    MCJ_CID_PHANTOM_REFERENCE = 416,
    MCJ_CID_REFERENCE_QUEUE = 417,
    MCJ_CID_CYCLIC_BARRIER = 418,
    MCJ_CID_BROKEN_BARRIER_EXCEPTION = 419,
    MCJ_CID_PRIORITY_BLOCKING_QUEUE = 420,
    MCJ_CID_ENUM_SET = 421,
    MCJ_CID_STREAM = 422,
    MCJ_CID_INT_STREAM = 423,
    MCJ_CID_COLLECTORS = 424,
    MCJ_CID_COLLECTOR = 425,
    MCJ_CID_INVALID_MARK_EXCEPTION = 426,
    MCJ_CID_SYSTEM_LOGGER = 427,
    MCJ_CID_SYSTEM_LOGGER_LEVEL = 428,
    MCJ_CID_OBJECT_STREAM_FIELD = 429,

    // Additional runtime classes (Milestone 3)
    MCJ_CID_SHORT_BUFFER = 430,
    MCJ_CID_LONG_BUFFER = 431,
    MCJ_CID_FLOAT_BUFFER = 432,
    MCJ_CID_DOUBLE_BUFFER = 433,
    MCJ_CID_CHARSET_DECODER = 434,
    MCJ_CID_CHARSET_ENCODER = 435,
    MCJ_CID_CODING_ERROR_ACTION = 436,
    MCJ_CID_CODER_RESULT = 437,
    MCJ_CID_CHARACTER_CODING_EXCEPTION = 438,
    MCJ_CID_MALFORMED_INPUT_EXCEPTION = 439,
    MCJ_CID_UNMAPPABLE_CHARACTER_EXCEPTION = 440,
    MCJ_CID_LOCK = 441,
    MCJ_CID_READ_WRITE_LOCK = 442,
    MCJ_CID_REENTRANT_READ_WRITE_LOCK = 443,
    MCJ_CID_CHARACTER_UNICODE_BLOCK = 444,
    MCJ_CID_MATCH_RESULT = 445,
    MCJ_CID_COLLECTOR_CHARACTERISTICS = 446,
    MCJ_CID_ARRAY_BLOCKING_QUEUE = 447,
    MCJ_CID_LINKED_BLOCKING_DEQUE = 448,
    MCJ_CID_LINKED_TRANSFER_QUEUE = 449,
    MCJ_CID_SYNCHRONOUS_QUEUE = 450,
    MCJ_CID_ENUMERATION = 451,
    MCJ_CID_URL_DECODER = 452,
    MCJ_CID_ENUM_MAP = 453,
    MCJ_CID_ABSTRACT_COLLECTION = 454,
    MCJ_CID_ABSTRACT_LIST = 455,
    MCJ_CID_ABSTRACT_SET = 456,
    MCJ_CID_ABSTRACT_QUEUE = 457,
    MCJ_CID_ABSTRACT_MAP = 458,
    MCJ_CID_ANNOTATION = 459,
    MCJ_CID_REFLECT_TYPE = 460,
    MCJ_CID_CONCURRENT_MAP = 461,

    // SDK-tool Phase A (apksigner: IO/NIO/Jar/Util/Security/Crypto)
    MCJ_CID_CONSOLE = 462,
    MCJ_CID_PUSHBACK_INPUTSTREAM = 463,
    MCJ_CID_RANDOM_ACCESS_FILE = 464,
    MCJ_CID_SECURITY_MANAGER = 465,
    MCJ_CID_URL = 466,
    MCJ_CID_FILE_CHANNEL = 467,
    MCJ_CID_STANDARD_COPY_OPTION = 468,
    MCJ_CID_COPY_OPTION = 469,
    MCJ_CID_LINK_OPTION = 470,
    MCJ_CID_MESSAGE_FORMAT = 471,
    MCJ_CID_INSTANT = 472,
    MCJ_CID_PHASER = 475,
    MCJ_CID_JAR_MANIFEST = 476,
    MCJ_CID_JAR_ATTRIBUTES = 477,
    MCJ_CID_JAR_ATTRIBUTES_NAME = 478,
    MCJ_CID_LOGGER = 479,
    MCJ_CID_LOG_LEVEL = 480,
    MCJ_CID_LONG_STREAM = 481,
    MCJ_CID_GENERAL_SECURITY_EXCEPTION = 482,
    MCJ_CID_DIGEST_EXCEPTION = 483,
    MCJ_CID_INVALID_ALG_PARAM_EXCEPTION = 484,
    MCJ_CID_INVALID_KEY_EXCEPTION = 485,
    MCJ_CID_KEY_STORE_EXCEPTION = 486,
    MCJ_CID_NO_SUCH_ALGORITHM_EXCEPTION = 487,
    MCJ_CID_NO_SUCH_PROVIDER_EXCEPTION = 488,
    MCJ_CID_SIGNATURE_EXCEPTION = 489,
    MCJ_CID_UNRECOVERABLE_KEY_EXCEPTION = 490,
    MCJ_CID_ACCESS_CONTROLLER = 491,
    MCJ_CID_PRIVILEGED_ACTION = 492,
    MCJ_CID_KEY = 493,
    MCJ_CID_PUBLIC_KEY = 494,
    MCJ_CID_PRIVATE_KEY = 495,
    MCJ_CID_PRINCIPAL = 496,
    MCJ_CID_PROVIDER = 497,
    MCJ_CID_SECURITY = 498,
    MCJ_CID_MESSAGE_DIGEST = 499,
    MCJ_CID_SIGNATURE = 500,
    MCJ_CID_KEY_FACTORY = 501,
    MCJ_CID_KEY_STORE = 502,
    MCJ_CID_CERTIFICATE = 503,
    MCJ_CID_X509_CERTIFICATE = 504,
    MCJ_CID_CERTIFICATE_FACTORY = 505,
    MCJ_CID_CERTIFICATE_EXCEPTION = 506,
    MCJ_CID_CERTIFICATE_ENCODING_EXCEPTION = 507,
    MCJ_CID_CERTIFICATE_EXPIRED_EXCEPTION = 508,
    MCJ_CID_CERTIFICATE_NOT_YET_VALID_EXCEPTION = 509,
    MCJ_CID_CERTIFICATE_PARSING_EXCEPTION = 510,
    MCJ_CID_RSA_KEY = 511,
    MCJ_CID_EC_KEY = 512,
    MCJ_CID_DSA_KEY = 513,
    MCJ_CID_DSA_PARAMS = 514,
    MCJ_CID_KEY_SPEC = 515,
    MCJ_CID_ALG_PARAM_SPEC = 516,
    MCJ_CID_ENCODED_KEY_SPEC = 517,
    MCJ_CID_PKCS8_ENCODED_KEY_SPEC = 518,
    MCJ_CID_X509_ENCODED_KEY_SPEC = 519,
    MCJ_CID_MGF1_PARAM_SPEC = 520,
    MCJ_CID_PSS_PARAM_SPEC = 521,
    MCJ_CID_EC_PARAM_SPEC = 522,
    MCJ_CID_INVALID_KEY_SPEC_EXCEPTION = 523,
    MCJ_CID_X500_PRINCIPAL = 524,
    MCJ_CID_SECRET_KEY = 525,
    MCJ_CID_SECRET_KEY_FACTORY = 526,
    MCJ_CID_ENCRYPTED_PRIVATE_KEY_INFO = 527,
    MCJ_CID_PBE_KEY_SPEC = 528,
    MCJ_CID_CONSCRYPT_NATIVE_CRYPTO = 529,
    MCJ_CID_THREAD_POOL_EXECUTOR = 530,
    MCJ_CID_CALLER_RUNS_POLICY = 531,
    MCJ_CID_REJECTED_EXECUTION_HANDLER = 532,

    // SDK-tool Phase B (d8/r8)
    MCJ_CID_OBJECT_OUTPUT_STREAM = 533,
    MCJ_CID_UNCHECKED_IO_EXCEPTION = 534,
    MCJ_CID_INTERNAL_ERROR = 535,
    MCJ_CID_TYPE_NOT_PRESENT_EXCEPTION = 536,
    MCJ_CID_GENERIC_SIGNATURE_FORMAT_ERROR = 537,
    MCJ_CID_RETENTION_POLICY = 538,
    MCJ_CID_URI = 539,
    MCJ_CID_MAPPED_BYTE_BUFFER = 540,
    MCJ_CID_FILE_CHANNEL_MAP_MODE = 541,
    MCJ_CID_FILE_SYSTEM = 542,
    MCJ_CID_FILE_SYSTEMS = 543,
    MCJ_CID_FILE_SYSTEM_EXCEPTION = 544,
    MCJ_CID_OPEN_OPTION = 545,
    MCJ_CID_STANDARD_OPEN_OPTION = 546,
    MCJ_CID_FILE_VISIT_OPTION = 547,
    MCJ_CID_FILE_VISIT_RESULT = 548,
    MCJ_CID_PRIVILEGED_EXCEPTION_ACTION = 549,
    MCJ_CID_SIMPLE_IMMUTABLE_ENTRY = 550,
    MCJ_CID_ABSTRACT_SEQUENTIAL_LIST = 551,
    MCJ_CID_SERVICE_LOADER = 552,
    MCJ_CID_SPLITERATOR = 553,
    MCJ_CID_SPLITERATOR_OF_INT = 554,
    MCJ_CID_SPLITERATORS = 555,
    MCJ_CID_ABSTRACT_SPLITERATOR = 556,
    MCJ_CID_CHM_KEY_SET_VIEW = 557,
    MCJ_CID_FORK_JOIN_POOL = 558,
    MCJ_CID_ABSTRACT_EXECUTOR_SERVICE = 559,
    MCJ_CID_CANCELLATION_EXCEPTION = 560,
    MCJ_CID_REJECTED_EXECUTION_EXCEPTION = 561,
    MCJ_CID_CONCURRENT_LINKED_DEQUE = 562,
    MCJ_CID_CONCURRENT_SKIP_LIST_MAP = 563,
    MCJ_CID_CONCURRENT_SKIP_LIST_SET = 564,
    MCJ_CID_ABSTRACT_OWNABLE_SYNCHRONIZER = 565,
    MCJ_CID_BASE_STREAM = 566,
    MCJ_CID_STREAM_SUPPORT = 567,
    MCJ_CID_ZIP_FILE = 568,
    MCJ_CID_XML_INPUT_FACTORY = 569,
    MCJ_CID_XML_STREAM_READER = 570,
    MCJ_CID_UNSAFE = 571,
    MCJ_CID_CHAR_ARRAY_READER = 572,
    MCJ_CID_PUSHBACK_READER = 573,
    MCJ_CID_CHAR_ARRAY_WRITER = 574,

    MCJ_CID_REFLECT_PROXY = 583,
    MCJ_CID_INVOCATION_HANDLER = 584,

    // cls_ids 638..649 are defined in mcj_rt_util.cpp / mcj_rt_lang.cpp
    MCJ_CID_FILE_DESCRIPTOR = 650,
    MCJ_CID_THREAD_STATE = 651,
    MCJ_CID_THREAD_UNCAUGHT_EXCEPTION_HANDLER = 652,
    MCJ_CID_KEY_STORE_LOAD_STORE_PARAMETER = 653,
    MCJ_CID_SYNC_FAILED_EXCEPTION = 654,
    MCJ_CID_LOCALE_BUILDER = 655,
    MCJ_CID_ATOMIC_INTEGER_FIELD_UPDATER = 656,
    MCJ_CID_ATOMIC_LONG_FIELD_UPDATER = 657,
    MCJ_CID_ATOMIC_REFERENCE_FIELD_UPDATER = 658,
    MCJ_CID_THREAD_FACTORY = 659,
    MCJ_CID_DEFAULT_THREAD_FACTORY = 660,
    MCJ_CID_DECIMAL_FORMAT_SYMBOLS = 661,
    MCJ_CID_SECURE_RANDOM = 662,
    MCJ_CID_KEY_PAIR = 663,
    MCJ_CID_KEY_PAIR_GENERATOR = 664,
    MCJ_CID_EXECUTOR = 665,
    MCJ_CID_RUNNABLE_FUTURE = 666,
    MCJ_CID_FUTURE_TASK = 667,
    MCJ_CID_FILENAME_FILTER = 668,
    MCJ_CID_SINGLETON_LIST = 669,
    MCJ_CID_ACCESSIBLE_OBJECT = 670,
    MCJ_CID_THREAD_GROUP = 671,

    // User classes start at 1000
    MCJ_CID_USER_BASE = 1000,
};

struct McjFieldInfo {
    const char* name;
    const char* desc;
    uint32_t flags;
    size_t offset;       // byte offset for instance fields (0 for static)
    void* static_addr;   // address of static field storage (nullptr for instance)
};

struct McjMethodInfo {
    const char* name;
    const char* desc;
    uint32_t flags;
    McjTrampolineFn invoke;
};

enum McjBaseKind : int32_t {
    MCJ_BASE_OBJ = 0,
    MCJ_BASE_THROWABLE = 1,
    MCJ_BASE_ENUM = 2,
    MCJ_BASE_NUMBER = 3,
    MCJ_BASE_INPUT_STREAM = 4,
    MCJ_BASE_FILTER_INPUT_STREAM = 5,
    MCJ_BASE_OUTPUT_STREAM = 6,
    MCJ_BASE_FILTER_OUTPUT_STREAM = 7,
    MCJ_BASE_DATA_OUTPUT_STREAM = 8,
    MCJ_BASE_PRINT_STREAM = 9,
    MCJ_BASE_READER = 10,
    MCJ_BASE_WRITER = 11,
    MCJ_BASE_RANDOM = 12,
    MCJ_BASE_LIST = 13,
    MCJ_BASE_SET = 14,
    MCJ_BASE_MAP = 15,
    MCJ_BASE_THREAD = 16,
    MCJ_BASE_URL_LOADER = 17,
    MCJ_BASE_REF = 18,
    MCJ_BASE_BYTEARRAY_INPUT_STREAM = 19,
    MCJ_BASE_BYTEARRAY_OUTPUT_STREAM = 20,
    MCJ_BASE_MAP_ENTRY = 21,
    MCJ_BASE_THREAD_LOCAL = 22,
    MCJ_BASE_ATOMIC_REF = 23,
    MCJ_BASE_REENTRANT_LOCK = 24,
    MCJ_BASE_EXECUTOR = 25,
    MCJ_BASE_FUTURE_TASK = 26,
    MCJ_BASE_COUNT = 27,
};

struct McjObjHooks {
    int32_t base_kind;                                              // [0]
    uint32_t ref_offset_count;                                      // [1]
    const uint32_t* ref_offsets;                                    // [2]
    McjObj* (*j_toString)(McjObj*);                                 // [3]
    int32_t (*j_equals)(McjObj*, McjObj*);                          // [4]
    int32_t (*j_hashCode)(McjObj*);                                 // [5]
    McjObj* (*j_clone)(McjObj*);                                    // [6]
    int32_t (*j_compareTo)(McjObj*, McjObj*);                       // [7]
    int32_t (*j_compare)(McjObj*, McjObj*, McjObj*);                // [8]
    void (*j_run)(McjObj*);                                         // [9]
    void (*j_close)(McjObj*);                                       // [10]
    McjObj* (*j_iterator)(McjObj*);                                 // [11]
    int32_t (*j_hasNext)(McjObj*);                                  // [12]
    McjObj* (*j_next)(McjObj*);                                     // [13]
    int32_t (*j_charSequenceLength)(McjObj*);                       // [14]
    int32_t (*j_charSequenceCharAt)(McjObj*, int32_t);              // [15]
    McjObj* (*j_apply)(McjObj*, McjObj*);                           // [16]
    McjObj* (*j_biApply)(McjObj*, McjObj*, McjObj*);                // [17]
    int32_t (*j_test)(McjObj*, McjObj*);                            // [18]
    void (*j_accept)(McjObj*, McjObj*);                             // [19]
    void (*j_biAccept)(McjObj*, McjObj*, McjObj*);                  // [20]
    McjObj* (*j_get)(McjObj*);                                      // [21]
    int32_t (*j_removeEldestEntry)(McjObj*, McjObj*);               // [22]
    int32_t (*num_int_value)(McjObj*);                              // [23]
    int64_t (*num_long_value)(McjObj*);                             // [24]
    float (*num_float_value)(McjObj*);                              // [25]
    double (*num_double_value)(McjObj*);                            // [26]
    int32_t (*is_read)(McjObj*);                                    // [27]
    int32_t (*is_read_buf)(McjObj*, McjObj*, int32_t, int32_t);     // [28]
    int64_t (*is_skip)(McjObj*, int64_t);                           // [29]
    int32_t (*is_available)(McjObj*);                               // [30]
    void (*is_close)(McjObj*);                                      // [31]
    void (*is_mark)(McjObj*, int32_t);                              // [32]
    void (*is_reset)(McjObj*);                                      // [33]
    int32_t (*is_mark_supported)(McjObj*);                          // [34]
    void (*os_write)(McjObj*, int32_t);                             // [35]
    void (*os_write_buf)(McjObj*, McjObj*, int32_t, int32_t);       // [36]
    void (*os_flush)(McjObj*);                                      // [37]
    void (*os_close)(McjObj*);                                      // [38]
    int32_t (*rdr_read)(McjObj*);                                   // [39]
    int32_t (*rdr_read_buf)(McjObj*, McjObj*, int32_t, int32_t);    // [40]
    int32_t (*rdr_ready)(McjObj*);                                  // [41]
    void (*rdr_close)(McjObj*);                                     // [42]
    void (*wr_write_char)(McjObj*, int32_t);                        // [43]
    void (*wr_write_buf)(McjObj*, McjObj*, int32_t, int32_t);       // [44]
    void (*wr_write_str)(McjObj*, McjObj*, int32_t, int32_t);       // [45]
    void (*wr_flush)(McjObj*);                                      // [46]
    void (*wr_close)(McjObj*);                                      // [47]
    int32_t (*rnd_next)(McjObj*, int32_t);                          // [48]
};

struct McjClassInfo {
    int32_t cls_id;
    const char* name;       // internal JVM name e.g. "java/lang/String", "[I"
    const char* dot_name;   // Class.getName() e.g. "java.lang.String", "[I"
    uint32_t flags;
    const McjClassInfo* super_class;
    const McjClassInfo* const* interfaces;
    uint32_t interface_count;
    const McjClassInfo* component_type;
    const McjClassInfo* element_type;
    uint8_t array_dims;
    uint8_t prim_kind;
    size_t instance_size;
    McjObj* (*clone_fn)(const McjObj*);
    McjObj* (*new_instance_fn)();
    const McjFieldInfo* fields;
    uint32_t field_count;
    const McjMethodInfo* methods;
    uint32_t method_count;
    mutable McjClass* java_class_obj;
    const McjObjHooks* hooks = nullptr;
};

// ---------------------------------------------------------------------------
// 3. Garbage Collector / Memory Management Abstraction
// ---------------------------------------------------------------------------
struct McjGcVisitor {
    virtual ~McjGcVisitor() = default;
    virtual void visit(McjObj* obj) = 0;
};

enum McjGcBits : uint32_t {
    MCJ_GC_NONE          = 0,
    MCJ_GC_MANAGED       = 1u << 0, // allocated via mcj_alloc<T>, tracked by GC
    MCJ_GC_MARKED        = 1u << 1, // reachable during current mark phase
    MCJ_GC_PINNED        = 1u << 2, // never collected (interned strings, boxed cache, etc.)
    MCJ_GC_UNSIZED_ALLOC = 1u << 3, // allocated via ::operator new(total_size) in mcjc_new_subobj/clone
};

void mcj_gc_register_object(McjObj* obj, size_t approx_bytes);
void mcj_gc_pin_object(McjObj* obj);
void mcj_register_static_root(McjObj** root_ptr);
void mcj_gc_collect();
size_t mcj_gc_live_object_count();
size_t mcj_gc_total_allocated_bytes();
size_t mcj_gc_arena_size();
size_t mcj_gc_arena_count();
size_t mcj_gc_munmap_count();
size_t mcj_gc_cycle_count();
void mcj_gc_record_external_bytes(size_t bytes);
void* mcj_alloc_bytes(size_t n);
void mcj_free_bytes(void* p);

#if MCJ_GC_MODE == 0
// Lock-free thread-local allocation buffer (TLAB) backed by contiguous slab blocks.
// Trivially constructible/destructible (zero-initialized TLS, no init guard on fast path).
struct McjTlab {
    uint8_t* cur;
    uint8_t* end;
    uint8_t* slab_start;
    size_t next_block_size;
};
extern constinit thread_local McjTlab g_mcj_tlab;
void* mcj_tlab_alloc_slow(size_t size, size_t align);
size_t mcj_arena_total_slab_bytes();
size_t mcj_arena_block_count();

inline void* mcj_tlab_alloc(size_t size, size_t align = 16) {
    if (align < 16) align = 16;
    if (size > SIZE_MAX - align) [[unlikely]] return mcj_tlab_alloc_slow(size, align);
    size_t rounded = (size == 0) ? 16 : ((size + align - 1) & ~(align - 1));
    McjTlab& t = g_mcj_tlab;
    if (t.cur != nullptr) [[likely]] {
        uintptr_t p = (reinterpret_cast<uintptr_t>(t.cur) + (align - 1)) & ~(align - 1);
        uint8_t* next = reinterpret_cast<uint8_t*>(p) + rounded;
        if (next >= t.cur && next <= t.end) [[likely]] {
            t.cur = next;
            return reinterpret_cast<void*>(p);
        }
    }
    return mcj_tlab_alloc_slow(rounded, align);
}

struct [[maybe_unused]] McjGcDeferGuard {
    constexpr McjGcDeferGuard() noexcept {}
    ~McjGcDeferGuard() noexcept {}
};
struct [[maybe_unused]] McjGcKeep {
    constexpr explicit McjGcKeep(const void*) noexcept {}
    ~McjGcKeep() noexcept {}
};
#else
// Arena-backed, segregated-size-class, lock-free thread-local allocator for --gc=stw.
constexpr size_t kMcjGcNumClasses = 24;
constexpr size_t kMcjGcMaxSmall = 8192;
constexpr size_t kMcjGcSlabSize = 65536;
constexpr size_t kMcjGcSlabDataOff = 1536;
constexpr size_t kMcjGcAllocBitsOff = 64;
constexpr size_t kMcjGcMarkBitsOff = 416;
constexpr size_t kMcjGcDtorBitsOff = 768;
constexpr size_t kMcjGcDrainBitsOff = 1120;
static_assert((kMcjGcSlabDataOff & 15u) == 0u, "kMcjGcSlabDataOff must be 16-byte aligned");

inline constexpr uint16_t kMcjGcClassSizes[kMcjGcNumClasses] = {
    24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192,
    256, 320, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192
};
inline constexpr uint32_t kMcjGcClassRecips[kMcjGcNumClasses] = {
    0x0aaaaaabu, 0x08000000u, 0x06666667u, 0x05555556u, 0x04924925u, 0x04000000u,
    0x03333334u, 0x02aaaaabu, 0x02492493u, 0x02000000u, 0x0199999au, 0x01555556u,
    0x01000000u, 0x00cccccdu, 0x00aaaaabu, 0x00800000u, 0x00555556u, 0x00400000u,
    0x002aaaabu, 0x00200000u, 0x00155556u, 0x00100000u, 0x000aaaabu, 0x00080000u
};

inline constexpr auto kMcjGcSmallClassLut = []() noexcept {
    struct { uint8_t v[129]; } t{};
    for (uint32_t q = 0; q <= 128u; ++q) {
        uint32_t sz = q << 3;
        uint32_t sc = 0;
        while (sc + 1u < kMcjGcNumClasses && kMcjGcClassSizes[sc] < sz) ++sc;
        t.v[q] = static_cast<uint8_t>(sc);
    }
    return t;
}();

constexpr uint32_t mcj_gc_size_class(size_t sz) noexcept {
    if (sz <= 1024u) [[likely]] {
        return kMcjGcSmallClassLut.v[(sz + 7u) >> 3];
    }
    if (sz <= 2048u) return (sz <= 1536u) ? 18u : 19u;
    if (sz <= 4096u) return (sz <= 3072u) ? 20u : 21u;
    return (sz <= 6144u) ? 22u : 23u;
}
static_assert([]() {
    for (size_t sz = 0; sz <= 1024u; ++sz) {
        uint32_t sc = mcj_gc_size_class(sz);
        if (sc >= kMcjGcNumClasses || kMcjGcClassSizes[sc] < sz) return false;
        if (sc > 0u && kMcjGcClassSizes[sc - 1u] >= sz) return false;
    }
    return true;
}(), "kMcjGcSmallClassLut mismatch");

constexpr uint32_t mcj_gc_div_class(uint32_t rel, uint32_t sc) noexcept {
    return static_cast<uint32_t>((static_cast<uint64_t>(rel) * kMcjGcClassRecips[sc]) >> 32);
}

struct McjGcTlsFast {
    uint32_t defer_depth;
    uint32_t _pad;
    uint8_t* bump_cur[kMcjGcNumClasses];
    uint8_t* bump_end[kMcjGcNumClasses];
    void* free_head[kMcjGcNumClasses];
};
extern constinit thread_local McjGcTlsFast g_mcj_gc_tls;

void* mcj_gc_alloc_slow(size_t size);
void mcj_gc_publish_large(McjObj* obj, size_t size, bool needs_dtor);
void mcj_gc_abort_raw(void* mem, size_t size);
void mcj_gc_mark_needs_dtor(McjObj* obj);
void mcj_gc_register_current_thread();
void mcj_gc_unregister_current_thread();

struct McjGcDeferGuard {
    McjGcDeferGuard() noexcept {
        uint32_t d = __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED);
        __atomic_store_n(&g_mcj_gc_tls.defer_depth, d + 1u, __ATOMIC_RELAXED);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ~McjGcDeferGuard() noexcept {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        uint32_t d = __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED);
        if (d > 0u) __atomic_store_n(&g_mcj_gc_tls.defer_depth, d - 1u, __ATOMIC_RELAXED);
    }
    McjGcDeferGuard(const McjGcDeferGuard&) = delete;
    McjGcDeferGuard& operator=(const McjGcDeferGuard&) = delete;
};

// Pins an owning GC object on the C++ stack for the entire scope so Clang -O3
// cannot drop `self` while iterating its glibc-heap std::vector/u16string/PIMPL.
struct [[maybe_unused]] McjGcKeep {
    const void* volatile p;
    explicit McjGcKeep(const void* o) noexcept : p(o) {}
    ~McjGcKeep() noexcept {
        asm volatile("" :: "m"(p) : "memory");
        (void)p;
    }
    McjGcKeep(const McjGcKeep&) = delete;
    McjGcKeep& operator=(const McjGcKeep&) = delete;
};

// Try to pop a slot of size class `sc` from the current thread's TLS bump cursor
// or free list without invoking mcj_gc_alloc_slow. Caller MUST hold McjGcDeferGuard.
// Both bump_cur[sc] and bump_end[sc] are maintained as a pair (either both nullptr,
// where C++20 [expr.add] yields 0, or bump_cur <= bump_end within the same slab).
[[gnu::always_inline]] inline void* mcj_gc_try_alloc_tls_sc(uint32_t sc) noexcept {
    uint32_t ss = kMcjGcClassSizes[sc];
    uint8_t* p = g_mcj_gc_tls.bump_cur[sc];
    if (static_cast<size_t>(g_mcj_gc_tls.bump_end[sc] - p) >= ss) [[likely]] {
        g_mcj_gc_tls.bump_cur[sc] = p + ss;
        return p;
    }
    void* f = g_mcj_gc_tls.free_head[sc];
    if (f != nullptr) [[likely]] {
        void* next = *reinterpret_cast<void**>(f);
        if (next != nullptr) __builtin_prefetch(next, 1, 1);
        g_mcj_gc_tls.free_head[sc] = next;
        return f;
    }
    return nullptr;
}

[[gnu::always_inline]] inline void* mcj_gc_alloc_fast_sc(uint32_t sc, size_t size) {
    if (void* mem = mcj_gc_try_alloc_tls_sc(sc)) [[likely]] {
        return mem;
    }
    return mcj_gc_alloc_slow(size);
}

[[gnu::always_inline]] inline void* mcj_gc_alloc_fast(size_t size) {
    if (size > kMcjGcMaxSmall) [[unlikely]] return mcj_gc_alloc_slow(size);
    return mcj_gc_alloc_fast_sc(mcj_gc_size_class(size), size);
}

[[gnu::always_inline]] inline void mcj_gc_publish_small_sc(void* mem, uint32_t sc, bool needs_dtor) noexcept {
    uintptr_t w = reinterpret_cast<uintptr_t>(mem);
    auto* hdr = reinterpret_cast<uint8_t*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
    uint32_t rel = static_cast<uint32_t>(w - reinterpret_cast<uintptr_t>(hdr) - kMcjGcSlabDataOff);
    uint32_t idx = mcj_gc_div_class(rel, sc);
    auto* alloc_bits = reinterpret_cast<uint64_t*>(hdr + kMcjGcAllocBitsOff);
    alloc_bits[idx >> 6] |= (1ULL << (idx & 63u));
    if (needs_dtor) {
        auto* dtor_bits = reinterpret_cast<uint64_t*>(hdr + kMcjGcDtorBitsOff);
        __atomic_fetch_or(&dtor_bits[idx >> 6], 1ULL << (idx & 63u), __ATOMIC_RELAXED);
    }
}

[[gnu::always_inline]] inline void mcj_gc_publish_small(void* mem, size_t size, bool needs_dtor) noexcept {
    mcj_gc_publish_small_sc(mem, mcj_gc_size_class(size), needs_dtor);
}

template <typename T>
struct McjArrayElemTrait : std::false_type {};
template <typename E>
struct McjArrayElemTrait<McjPrimArray<E>> : std::true_type {
    using elem_type = E;
};
template <>
struct McjArrayElemTrait<McjObjArray> : std::true_type {
    using elem_type = McjObj*;
};

[[noreturn]] void mcj_throw_oom(const char* detail = nullptr);

template <typename T>
struct McjGcTrivialPayload : std::false_type {};
template <typename T>
struct McjGcDynamicDtor : std::false_type {};
template <> struct McjGcTrivialPayload<McjObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjClass> : std::true_type {};
#endif

// ---------------------------------------------------------------------------
// 4. Base Java Object (McjObj) & Monitor RAII
// ---------------------------------------------------------------------------
struct McjObj {
    static constexpr uintptr_t kGcBitsMask = 0xFu;

    const McjClassInfo* klass;
    // Low 4 bits store McjGcBits; upper bits store an alignas(16) McjMonitor* (or 0).
    std::atomic<uintptr_t> monitor_bits{0};

    explicit McjObj(const McjClassInfo* k) noexcept : klass(k) {}

    // Copy constructor for shallow Object.clone(): resets monitor and gc_bits
    McjObj(const McjObj& other) noexcept
        : klass(other.klass), monitor_bits(0) {}

    McjObj& operator=(const McjObj& other) noexcept {
        klass = other.klass;
        return *this;
    }

    uint32_t gc_bits_load(std::memory_order mo = std::memory_order_relaxed) const noexcept {
        return static_cast<uint32_t>(monitor_bits.load(mo) & kGcBitsMask);
    }
    // Single-threaded initialization for freshly constructed, unpublished objects.
    void gc_bits_set_init(uint32_t bits) noexcept {
        monitor_bits.store(static_cast<uintptr_t>(bits) & kGcBitsMask, std::memory_order_relaxed);
    }
    // Single-threaded STW mark/clear helpers that preserve any installed monitor pointer.
    void gc_bits_or_stw(uint32_t bits) noexcept {
        uintptr_t w = monitor_bits.load(std::memory_order_relaxed);
        monitor_bits.store(w | (static_cast<uintptr_t>(bits) & kGcBitsMask), std::memory_order_relaxed);
    }
    void gc_bits_clear_stw(uint32_t bits) noexcept {
        uintptr_t w = monitor_bits.load(std::memory_order_relaxed);
        monitor_bits.store(w & ~(static_cast<uintptr_t>(bits) & kGcBitsMask), std::memory_order_relaxed);
    }
    uint32_t gc_bits_fetch_or(uint32_t bits, std::memory_order mo = std::memory_order_relaxed) noexcept {
        return static_cast<uint32_t>(
            monitor_bits.fetch_or(static_cast<uintptr_t>(bits) & kGcBitsMask, mo) & kGcBitsMask);
    }
    McjMonitor* monitor_load(std::memory_order mo = std::memory_order_acquire) const noexcept {
        return reinterpret_cast<McjMonitor*>(monitor_bits.load(mo) & ~kGcBitsMask);
    }
    McjMonitor* monitor_try_install(McjMonitor* fresh) noexcept {
        uintptr_t cur = monitor_bits.load(std::memory_order_acquire);
        const uintptr_t ptr_bits = reinterpret_cast<uintptr_t>(fresh) & ~kGcBitsMask;
        while ((cur & ~kGcBitsMask) == 0u) {
            uintptr_t next = ptr_bits | (cur & kGcBitsMask);
            if (monitor_bits.compare_exchange_weak(cur, next,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire)) {
                return fresh;
            }
        }
        return reinterpret_cast<McjMonitor*>(cur & ~kGcBitsMask);
    }
    McjMonitor* monitor_take_dtor() noexcept {
        uintptr_t cur = monitor_bits.load(std::memory_order_relaxed);
        if ((cur & ~kGcBitsMask) == 0u) return nullptr;
        uintptr_t prev = monitor_bits.fetch_and(kGcBitsMask, std::memory_order_acq_rel);
        return reinterpret_cast<McjMonitor*>(prev & ~kGcBitsMask);
    }

    virtual ~McjObj();

    // Virtual hooks bridged to generated Java overrides (or runtime defaults)
    virtual McjString* j_toString();
    virtual bool j_equals(McjObj* other);
    virtual int32_t j_hashCode();
    virtual McjObj* j_clone();
    virtual int32_t j_compareTo(McjObj* other);
    virtual int32_t j_compare(McjObj* a, McjObj* b);
    virtual void j_run();
    virtual void j_close();
    virtual McjObj* j_iterator();
    virtual bool j_hasNext();
    virtual McjObj* j_next();
    virtual int32_t j_charSequenceLength();
    virtual uint16_t j_charSequenceCharAt(int32_t idx);
    virtual McjObj* j_apply(McjObj* arg);
    virtual McjObj* j_biApply(McjObj* a, McjObj* b);
    virtual bool j_test(McjObj* arg);
    virtual void j_accept(McjObj* arg);
    virtual void j_biAccept(McjObj* a, McjObj* b);
    virtual McjObj* j_get();
    virtual void mcj_trace(McjGcVisitor& v);
};
static_assert(sizeof(McjObj) == 24, "McjObj header must be 24 bytes");
static_assert(alignof(McjObj) == 8, "McjObj alignment must be 8 bytes");
static_assert(((MCJ_GC_MANAGED | MCJ_GC_MARKED | MCJ_GC_PINNED | MCJ_GC_UNSIZED_ALLOC) &
               ~McjObj::kGcBitsMask) == 0u,
              "McjGcBits must fit in McjObj::kGcBitsMask");

// Pure pointer-address mix for System.identityHashCode / IdentityHashMap.
// Both --gc=stw (slab mark-sweep) and --gc=none (TLAB) are strictly non-moving,
// so the address is immutable for the object's lifetime and hashing it directly
// avoids cache-line loads/dirtying on identity-keyed map probes and rehashes.
inline uint32_t mcj_identity_hash_ptr(const void* obj) noexcept {
    if (!obj) return 0u;
    uint64_t x = reinterpret_cast<uintptr_t>(obj);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    uint32_t h = static_cast<uint32_t>(x & 0x7fffffffULL);
    return h ? h : 1u;
}

#if MCJ_GC_MODE != 0
// Out-of-line slow path for mcj_alloc_array_stw (TLS slab miss, elem_bytes > 64 B,
// medium calloc-backed 8129..65536 B, large mmap > 65536 B, or negative length).
template <typename T>
[[gnu::noinline]] inline T* mcj_alloc_array_stw_slow(const McjClassInfo* cls, int32_t len_i) {
    using E = typename McjArrayElemTrait<T>::elem_type;
    constexpr size_t kArrTailOff = 64u;
    size_t n = len_i > 0 ? static_cast<size_t>(len_i) : 0u;
    if (n > (SIZE_MAX - kArrTailOff) / sizeof(E)) [[unlikely]] {
        mcj_throw_oom("array size overflow");
    }
    size_t elem_bytes = n * sizeof(E);
    if (elem_bytes <= kMcjGcMaxSmall - kArrTailOff) [[likely]] {
        size_t sz = (n == 0u) ? sizeof(T) : (kArrTailOff + elem_bytes);
        uint32_t sc = mcj_gc_size_class(sz);
        McjGcDeferGuard defer_guard;
        void* mem = mcj_gc_alloc_fast_sc(sc, sz);
        E* tail = nullptr;
        if (n != 0u) {
            tail = reinterpret_cast<E*>(static_cast<uint8_t*>(mem) + kArrTailOff);
            std::memset(tail, 0, elem_bytes);
        }
        T* obj = ::new (mem) T(cls, len_i, tail);
        obj->gc_bits_set_init(MCJ_GC_MANAGED);
        mcj_gc_publish_small_sc(obj, sc, false);
        return obj;
    }
    if (elem_bytes <= 65536u) {
        mcj_gc_record_external_bytes(elem_bytes);
        McjGcDeferGuard defer_guard;
        constexpr uint32_t kHdrSc = mcj_gc_size_class(sizeof(T));
        void* mem = mcj_gc_alloc_fast_sc(kHdrSc, sizeof(T));
        T* obj = nullptr;
        try {
            obj = ::new (mem) T(cls, len_i);
        } catch (...) {
            mcj_gc_abort_raw(mem, sizeof(T));
            throw;
        }
        obj->gc_bits_set_init(MCJ_GC_MANAGED);
        mcj_gc_publish_small_sc(obj, kHdrSc, true);
        return obj;
    }
    size_t sz = kArrTailOff + elem_bytes;
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_alloc_slow(sz);
    E* tail = reinterpret_cast<E*>(static_cast<uint8_t*>(mem) + kArrTailOff);
    T* obj = ::new (mem) T(cls, len_i, tail);
    obj->gc_bits_set_init(MCJ_GC_MANAGED);
    mcj_gc_publish_large(obj, sz, false);
    return obj;
}

// Inline-tail array allocation for --gc=stw:
//   - n == 0 or elem_bytes <= 64 B (TLS hit): leaf fast path (zero calls/spills/EH pad,
//     constant 16-byte SIMD zero stores covering the 16-byte-aligned slab slot tail).
//   - elem_bytes 65..8128 B (or TLS miss): inline right after 64 B header in GC slab.
//   - 8129..65536 B: 64 B slab header + calloc backing (avoids mmap/munmap TLB storms on I/O buffers).
//   - > 65536 B: inline right after 64 B header inside OS zero-filled GcLargeObj mmap (zero memset/dtor).
template <typename T>
inline T* mcj_alloc_array_stw(const McjClassInfo* cls, int32_t len_i) {
    using E = typename McjArrayElemTrait<T>::elem_type;
    constexpr size_t kArrTailOff = 64u;
    constexpr uint32_t kTinyMaxElems = static_cast<uint32_t>(64u / sizeof(E));
    static_assert((kArrTailOff & 15u) == 0u, "array inline tail offset must be 16-byte aligned");
    static_assert(sizeof(T) <= kArrTailOff, "array header exceeds 64-byte inline tail offset");
    static_assert(kMcjGcClassSizes[mcj_gc_size_class(sizeof(T))] % alignof(T) == 0u,
                  "array header size class must preserve alignment");
    static_assert(kMcjGcClassSizes[mcj_gc_size_class(kArrTailOff + 1u)] >= kArrTailOff + 16u &&
                  kMcjGcClassSizes[mcj_gc_size_class(kArrTailOff + 17u)] >= kArrTailOff + 32u &&
                  kMcjGcClassSizes[mcj_gc_size_class(kArrTailOff + 33u)] >= kArrTailOff + 48u &&
                  kMcjGcClassSizes[mcj_gc_size_class(kArrTailOff + 49u)] >= kArrTailOff + 64u,
                  "tiny array slab classes must provide 16-byte-granular tail capacity");
    if (static_cast<uint32_t>(len_i) > kTinyMaxElems) [[unlikely]] {
        return mcj_alloc_array_stw_slow<T>(cls, len_i);
    }
    size_t n = static_cast<size_t>(len_i);
    size_t elem_bytes = n * sizeof(E);
    size_t sz = (n == 0u) ? sizeof(T) : (kArrTailOff + elem_bytes);
    uint32_t sc = mcj_gc_size_class(sz);
    {
        McjGcDeferGuard defer_guard;
        if (void* mem = mcj_gc_try_alloc_tls_sc(sc)) [[likely]] {
            E* tail = nullptr;
            if (n != 0u) {
                uint8_t* dst = static_cast<uint8_t*>(mem) + kArrTailOff;
                tail = reinterpret_cast<E*>(dst);
                std::memset(dst, 0, 16u);
                if (elem_bytes > 16u) {
                    std::memset(dst + 16u, 0, 16u);
                    if (elem_bytes > 32u) {
                        std::memset(dst + 32u, 0, 16u);
                        if (elem_bytes > 48u) std::memset(dst + 48u, 0, 16u);
                    }
                }
            }
            T* obj = ::new (mem) T(cls, len_i, tail);
            obj->gc_bits_set_init(MCJ_GC_MANAGED);
            mcj_gc_publish_small_sc(obj, sc, false);
            return obj;
        }
    }
    return mcj_alloc_array_stw_slow<T>(cls, len_i);
}
#endif

// Primary allocation entry point for all heap Java objects
template <typename T, typename... Args>
inline T* mcj_alloc(Args&&... args) {
    static_assert(std::is_base_of_v<McjObj, T>, "mcj_alloc<T> requires McjObj subclass");
#if MCJ_GC_MODE == 0
    constexpr size_t kAlign = alignof(T) > 16 ? alignof(T) : 16;
    void* mem = mcj_tlab_alloc(sizeof(T), kAlign);
    return ::new (mem) T(std::forward<Args>(args)...);
#else
    if constexpr (McjArrayElemTrait<T>::value && sizeof...(Args) == 2) {
        return mcj_alloc_array_stw<T>(std::forward<Args>(args)...);
    }
    static_assert(alignof(T) <= 16, "mcj_alloc<T> requires alignment <= 16");
    McjGcDeferGuard defer_guard;
    constexpr bool kIsSmall = sizeof(T) <= kMcjGcMaxSmall;
    void* mem = nullptr;
    if constexpr (kIsSmall) {
        constexpr uint32_t kSc = mcj_gc_size_class(sizeof(T));
        static_assert(kMcjGcClassSizes[kSc] % alignof(T) == 0u,
                      "size class must preserve T alignment");
        mem = mcj_gc_alloc_fast_sc(kSc, sizeof(T));
    } else {
        mem = mcj_gc_alloc_slow(sizeof(T));
    }
    T* obj = nullptr;
    if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
        obj = ::new (mem) T(std::forward<Args>(args)...);
    } else {
        try {
            obj = ::new (mem) T(std::forward<Args>(args)...);
        } catch (...) {
            mcj_gc_abort_raw(mem, sizeof(T));
            throw;
        }
    }
    obj->gc_bits_fetch_or(MCJ_GC_MANAGED, std::memory_order_relaxed);
    bool needs_dtor = !McjGcTrivialPayload<T>::value;
    if constexpr (McjGcDynamicDtor<T>::value) {
        needs_dtor = obj->gc_needs_dtor();
    }
    if constexpr (kIsSmall) {
        constexpr uint32_t kSc = mcj_gc_size_class(sizeof(T));
        mcj_gc_publish_small_sc(obj, kSc, needs_dtor);
    } else {
        mcj_gc_publish_large(obj, sizeof(T), needs_dtor);
    }
    return obj;
#endif
}

// Monitors & synchronization (JVMS §6.5 monitorenter/monitorexit)
void mcj_monitorenter(McjObj* obj);
void mcj_monitorexit(McjObj* obj);
void mcj_object_wait(McjObj* obj, int64_t timeout_ms, int32_t nanos);
void mcj_object_notify(McjObj* obj);
void mcj_object_notify_all(McjObj* obj);

struct McjMonitorGuard {
    McjObj* obj;
    explicit McjMonitorGuard(McjObj* o) : obj(o) { mcj_monitorenter(obj); }
    ~McjMonitorGuard() {
        if (obj) mcj_monitorexit(obj);
    }
    McjMonitorGuard(const McjMonitorGuard&) = delete;
    McjMonitorGuard& operator=(const McjMonitorGuard&) = delete;
};

// ---------------------------------------------------------------------------
// 5. Thread-Safe <clinit> Initialization (JVMS §5.5)
// ---------------------------------------------------------------------------
struct McjClinitState {
    std::atomic<int32_t> state{0};     // 0=uninit, 1=initializing, 2=initialized, 3=error
    std::atomic<uint64_t> owner_tid{0};
};

void mcj_clinit_exec_slow(McjClinitState* st, const McjClassInfo* cls, void (*body)());

inline void mcj_clinit_exec(McjClinitState* st, const McjClassInfo* cls, void (*body)()) {
    if (st->state.load(std::memory_order_acquire) == 2) return;
    mcj_clinit_exec_slow(st, cls, body);
}

// ---------------------------------------------------------------------------
// 6. Lightweight Thread-Local Stack Trace Frames
// ---------------------------------------------------------------------------
struct McjLineEntry {
    uint16_t start_pc;
    uint16_t line;
};

struct McjMethodMeta {
    const char* class_dot_name;
    const char* method_name;
    const char* source_file;
    const McjLineEntry* lines;
    uint32_t line_count;
};

struct McjStackFrame {
    const McjMethodMeta* meta;
    const int32_t* pc_ptr;
    McjStackFrame* prev;

    explicit McjStackFrame(const McjMethodMeta* m, const int32_t* pc = nullptr);
    ~McjStackFrame();

    McjStackFrame(const McjStackFrame&) = delete;
    McjStackFrame& operator=(const McjStackFrame&) = delete;
};

struct McjStackTraceEntry {
    std::string class_name;
    std::string method_name;
    std::string file_name;
    int32_t line_number = -1;
};

struct McjUnwindEntry {
    uintptr_t fn_addr;
    const McjMethodMeta* meta;
};

extern constinit thread_local uintptr_t mcj_tl_stack_limit;

void mcj_register_unwind_table(const McjUnwindEntry* entries, size_t count);
[[gnu::noinline]] void mcj_stack_check_slow(const void* sp);

// ---------------------------------------------------------------------------
// 7. Embedded JAR Resources & Runtime Lifecycle
// ---------------------------------------------------------------------------
struct McjResourceEntry {
    const char* path; // normalized, no leading '/'
    const uint8_t* data;
    size_t size;
};

void mcj_register_resources(const McjResourceEntry* entries, size_t count);
void mcj_rt_init(int argc, char** argv);
void mcj_rt_shutdown();
McjObjArray* mcj_make_main_args(int argc, char** argv);
void mcj_print_uncaught_exception(McjObj* ex);

// ---------------------------------------------------------------------------
// 8. Type Checks, Class Registry, MethodHandles & Exception Throwing Helpers
// ---------------------------------------------------------------------------
bool mcj_is_assignable_from(const McjClassInfo* target, const McjClassInfo* src);
int32_t mcj_instanceof(McjObj* obj, const McjClassInfo* target);
McjObj* mcj_checkcast(McjObj* obj, const McjClassInfo* target);
McjClass* mcj_get_class_obj(const McjClassInfo* ci);
const McjClassInfo* mcj_array_class(const McjClassInfo* comp);
void mcj_register_class(const McjClassInfo* ci);
const McjClassInfo* mcj_find_class_info(const char* internal_name);
McjObj* mcj_make_method_type(const char* desc);
McjObj* mcj_make_method_handle(uint8_t ref_kind, const char* owner, const char* name,
                               const char* desc, McjTrampolineFn fn);

[[noreturn]] void mcj_throw(McjObj* ex);
[[noreturn]] void mcj_throw_npe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_arith(const char* detail = "/ by zero");
[[noreturn]] void mcj_throw_aioobe(int32_t idx, int32_t len);
[[noreturn]] void mcj_throw_sioobe(int32_t idx, int32_t len);
[[noreturn]] void mcj_throw_ioobe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_neg_array_size(int32_t size);
[[noreturn]] void mcj_throw_array_store(const McjClassInfo* val_cls, const McjClassInfo* comp_cls);
[[noreturn]] void mcj_throw_class_cast(const McjClassInfo* from, const McjClassInfo* to);
[[noreturn]] void mcj_throw_abstract_method(const char* name = nullptr);
[[noreturn]] void mcj_throw_no_such_method(const char* name = nullptr);
[[noreturn]] void mcj_throw_no_class_def(const char* name = nullptr);
[[noreturn]] void mcj_throw_icce(const char* detail = nullptr);
[[noreturn]] void mcj_throw_illegal_monitor_state(const char* detail = nullptr);
[[noreturn]] void mcj_throw_iae(const char* detail = nullptr);
[[noreturn]] void mcj_throw_ise(const char* detail = nullptr);
[[noreturn]] void mcj_throw_nfe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_uoe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_nsee(const char* detail = nullptr);
[[noreturn]] void mcj_throw_cme(const char* detail = nullptr);
[[noreturn]] void mcj_throw_ioe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_fnfe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_eofe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_clone_not_supported(const char* detail = nullptr);
[[noreturn]] void mcj_throw_interrupted(const char* detail = nullptr);
[[noreturn]] void mcj_throw_cnfe(const char* detail = nullptr);
[[noreturn]] void mcj_throw_unsatisfied_link(const char* detail = nullptr);
[[noreturn]] void mcj_throw_security(const char* detail = nullptr);
[[noreturn]] void mcj_throw_buffer_overflow();
[[noreturn]] void mcj_throw_buffer_underflow();
[[noreturn]] void mcj_throw_pattern_syntax(const char* msg);
[[noreturn]] void mcj_throw_zip(const char* msg);
[[noreturn]] void mcj_throw_data_format(const char* msg);
[[noreturn]] void mcj_throw_stack_overflow();
[[noreturn]] void mcj_throw_illegal_charset_name(const char* msg);
[[noreturn]] void mcj_throw_unsupported_charset(const char* msg);
#if MCJ_GC_MODE == 0
[[noreturn]] void mcj_throw_oom(const char* detail = nullptr);
#endif
[[noreturn]] void mcj_throw_utf_data_format(const char* detail = nullptr);
[[noreturn]] void mcj_throw_sioobe_range(int32_t start, int32_t end, int32_t len);
[[noreturn]] void mcj_throw_sioobe_msg(const char* detail);

template <typename T>
inline T* mcj_check_null(T* p) {
    if (!p) [[unlikely]] mcj_throw_npe();
    return p;
}

// ---------------------------------------------------------------------------
// 9. Exact JVMS Arithmetic, Float/Double Conversion & Comparison Helpers
// ---------------------------------------------------------------------------
inline int32_t mcj_idiv(int32_t a, int32_t b) {
    if (b == 0) [[unlikely]] mcj_throw_arith("/ by zero");
    if (a == INT32_MIN && b == -1) [[unlikely]] return a;
    return a / b;
}

inline int32_t mcj_irem(int32_t a, int32_t b) {
    if (b == 0) [[unlikely]] mcj_throw_arith("/ by zero");
    if (a == INT32_MIN && b == -1) [[unlikely]] return 0;
    return a % b;
}

inline int64_t mcj_ldiv(int64_t a, int64_t b) {
    if (b == 0) [[unlikely]] mcj_throw_arith("/ by zero");
    if (a == INT64_MIN && b == -1) [[unlikely]] return a;
    return a / b;
}

inline int64_t mcj_lrem(int64_t a, int64_t b) {
    if (b == 0) [[unlikely]] mcj_throw_arith("/ by zero");
    if (a == INT64_MIN && b == -1) [[unlikely]] return 0;
    return a % b;
}

float mcj_frem(float a, float b);
double mcj_drem(double a, double b);

inline int32_t mcj_f2i(float v) {
    if (__builtin_isnan(v)) return 0;
    if (v >= 2147483648.0f) return INT32_MAX;
    if (v <= -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(v);
}

inline int64_t mcj_f2l(float v) {
    if (__builtin_isnan(v)) return 0;
    if (v >= 9223372036854775808.0f) return INT64_MAX;
    if (v <= -9223372036854775808.0f) return INT64_MIN;
    return static_cast<int64_t>(v);
}

inline int32_t mcj_d2i(double v) {
    if (__builtin_isnan(v)) return 0;
    if (v >= 2147483647.0) return INT32_MAX;
    if (v <= -2147483648.0) return INT32_MIN;
    return static_cast<int32_t>(v);
}

inline int64_t mcj_d2l(double v) {
    if (__builtin_isnan(v)) return 0;
    if (v >= 9223372036854775808.0) return INT64_MAX;
    if (v <= -9223372036854775808.0) return INT64_MIN;
    return static_cast<int64_t>(v);
}

inline int32_t mcj_fcmpl(float a, float b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return -1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}

inline int32_t mcj_fcmpg(float a, float b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return 1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}

inline int32_t mcj_dcmpl(double a, double b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return -1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}

inline int32_t mcj_dcmpg(double a, double b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return 1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}

inline float mcj_bits_to_float(uint32_t bits) {
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

inline double mcj_bits_to_double(uint64_t bits) {
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

inline uint32_t mcj_float_to_raw_bits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

inline uint64_t mcj_double_to_raw_bits(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

// ---------------------------------------------------------------------------
// 10. Extern Builtin McjClassInfo Globals
// ---------------------------------------------------------------------------
// Primitives
extern const McjClassInfo MCJ_CLS_PRIM_Z;
extern const McjClassInfo MCJ_CLS_PRIM_B;
extern const McjClassInfo MCJ_CLS_PRIM_C;
extern const McjClassInfo MCJ_CLS_PRIM_S;
extern const McjClassInfo MCJ_CLS_PRIM_I;
extern const McjClassInfo MCJ_CLS_PRIM_J;
extern const McjClassInfo MCJ_CLS_PRIM_F;
extern const McjClassInfo MCJ_CLS_PRIM_D;
extern const McjClassInfo MCJ_CLS_PRIM_V;

// Primitive & core arrays
extern const McjClassInfo MCJ_CLS_ARR_Z;
extern const McjClassInfo MCJ_CLS_ARR_B;
extern const McjClassInfo MCJ_CLS_ARR_C;
extern const McjClassInfo MCJ_CLS_ARR_S;
extern const McjClassInfo MCJ_CLS_ARR_I;
extern const McjClassInfo MCJ_CLS_ARR_J;
extern const McjClassInfo MCJ_CLS_ARR_F;
extern const McjClassInfo MCJ_CLS_ARR_D;
extern const McjClassInfo MCJ_CLS_ARR_OBJECT;
extern const McjClassInfo MCJ_CLS_ARR_STRING;

// Core classes & interfaces
extern const McjClassInfo MCJ_CLS_java_lang_Object;
extern const McjClassInfo MCJ_CLS_java_lang_Class;
extern const McjClassInfo MCJ_CLS_java_lang_String;
extern const McjClassInfo MCJ_CLS_java_lang_StringBuilder;
extern const McjClassInfo MCJ_CLS_java_lang_StringBuffer;
extern const McjClassInfo MCJ_CLS_java_lang_Enum;
extern const McjClassInfo MCJ_CLS_java_lang_CharSequence;
extern const McjClassInfo MCJ_CLS_java_lang_Comparable;
extern const McjClassInfo MCJ_CLS_java_lang_Cloneable;
extern const McjClassInfo MCJ_CLS_java_io_Serializable;
extern const McjClassInfo MCJ_CLS_java_lang_Iterable;
extern const McjClassInfo MCJ_CLS_java_lang_Runnable;
extern const McjClassInfo MCJ_CLS_java_lang_AutoCloseable;
extern const McjClassInfo MCJ_CLS_java_io_Closeable;
extern const McjClassInfo MCJ_CLS_java_lang_Appendable;
extern const McjClassInfo MCJ_CLS_java_io_Flushable;
extern const McjClassInfo MCJ_CLS_java_lang_Number;
extern const McjClassInfo MCJ_CLS_java_lang_Boolean;
extern const McjClassInfo MCJ_CLS_java_lang_Byte;
extern const McjClassInfo MCJ_CLS_java_lang_Character;
extern const McjClassInfo MCJ_CLS_java_lang_Short;
extern const McjClassInfo MCJ_CLS_java_lang_Integer;
extern const McjClassInfo MCJ_CLS_java_lang_Long;
extern const McjClassInfo MCJ_CLS_java_lang_Float;
extern const McjClassInfo MCJ_CLS_java_lang_Double;
extern const McjClassInfo MCJ_CLS_java_lang_Void;
extern const McjClassInfo MCJ_CLS_java_lang_StackTraceElement;
extern const McjClassInfo MCJ_CLS_java_lang_System;
extern const McjClassInfo MCJ_CLS_java_lang_Runtime;
extern const McjClassInfo MCJ_CLS_java_lang_Math;
extern const McjClassInfo MCJ_CLS_java_lang_StrictMath;
extern const McjClassInfo MCJ_CLS_java_lang_Thread;
extern const McjClassInfo MCJ_CLS_java_lang_ThreadLocal;
extern const McjClassInfo MCJ_CLS_java_lang_ClassLoader;
extern const McjClassInfo MCJ_CLS_java_lang_Record;
extern const McjClassInfo MCJ_CLS_java_lang_runtime_ObjectMethods;

// Throwable hierarchy
extern const McjClassInfo MCJ_CLS_java_lang_Throwable;
extern const McjClassInfo MCJ_CLS_java_lang_Error;
extern const McjClassInfo MCJ_CLS_java_lang_AssertionError;
extern const McjClassInfo MCJ_CLS_java_lang_VirtualMachineError;
extern const McjClassInfo MCJ_CLS_java_lang_StackOverflowError;
extern const McjClassInfo MCJ_CLS_java_lang_OutOfMemoryError;
extern const McjClassInfo MCJ_CLS_java_lang_LinkageError;
extern const McjClassInfo MCJ_CLS_java_lang_NoClassDefFoundError;
extern const McjClassInfo MCJ_CLS_java_lang_IncompatibleClassChangeError;
extern const McjClassInfo MCJ_CLS_java_lang_NoSuchMethodError;
extern const McjClassInfo MCJ_CLS_java_lang_NoSuchFieldError;
extern const McjClassInfo MCJ_CLS_java_lang_AbstractMethodError;
extern const McjClassInfo MCJ_CLS_java_lang_ExceptionInInitializerError;
extern const McjClassInfo MCJ_CLS_java_lang_UnsatisfiedLinkError;
extern const McjClassInfo MCJ_CLS_java_lang_VerifyError;
extern const McjClassInfo MCJ_CLS_java_lang_BootstrapMethodError;
extern const McjClassInfo MCJ_CLS_java_lang_ClassFormatError;
extern const McjClassInfo MCJ_CLS_java_lang_IllegalAccessError;
extern const McjClassInfo MCJ_CLS_java_lang_InstantiationError;
extern const McjClassInfo MCJ_CLS_java_lang_Exception;
extern const McjClassInfo MCJ_CLS_java_lang_RuntimeException;
extern const McjClassInfo MCJ_CLS_java_lang_NullPointerException;
extern const McjClassInfo MCJ_CLS_java_lang_ArithmeticException;
extern const McjClassInfo MCJ_CLS_java_lang_ClassCastException;
extern const McjClassInfo MCJ_CLS_java_lang_IndexOutOfBoundsException;
extern const McjClassInfo MCJ_CLS_java_lang_ArrayIndexOutOfBoundsException;
extern const McjClassInfo MCJ_CLS_java_lang_StringIndexOutOfBoundsException;
extern const McjClassInfo MCJ_CLS_java_lang_ArrayStoreException;
extern const McjClassInfo MCJ_CLS_java_lang_NegativeArraySizeException;
extern const McjClassInfo MCJ_CLS_java_lang_IllegalArgumentException;
extern const McjClassInfo MCJ_CLS_java_lang_NumberFormatException;
extern const McjClassInfo MCJ_CLS_java_lang_IllegalStateException;
extern const McjClassInfo MCJ_CLS_java_lang_UnsupportedOperationException;
extern const McjClassInfo MCJ_CLS_java_util_ConcurrentModificationException;
extern const McjClassInfo MCJ_CLS_java_util_NoSuchElementException;
extern const McjClassInfo MCJ_CLS_java_lang_SecurityException;
extern const McjClassInfo MCJ_CLS_java_lang_IllegalMonitorStateException;
extern const McjClassInfo MCJ_CLS_java_util_regex_PatternSyntaxException;
extern const McjClassInfo MCJ_CLS_java_nio_BufferOverflowException;
extern const McjClassInfo MCJ_CLS_java_nio_BufferUnderflowException;
extern const McjClassInfo MCJ_CLS_java_nio_ReadOnlyBufferException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_CompletionException;
extern const McjClassInfo MCJ_CLS_java_nio_charset_IllegalCharsetNameException;
extern const McjClassInfo MCJ_CLS_java_nio_charset_UnsupportedCharsetException;
extern const McjClassInfo MCJ_CLS_java_lang_InterruptedException;
extern const McjClassInfo MCJ_CLS_java_lang_CloneNotSupportedException;
extern const McjClassInfo MCJ_CLS_java_io_IOException;
extern const McjClassInfo MCJ_CLS_java_io_FileNotFoundException;
extern const McjClassInfo MCJ_CLS_java_io_EOFException;
extern const McjClassInfo MCJ_CLS_java_io_UnsupportedEncodingException;
extern const McjClassInfo MCJ_CLS_java_util_zip_ZipException;
extern const McjClassInfo MCJ_CLS_java_util_zip_DataFormatException;
extern const McjClassInfo MCJ_CLS_java_lang_ReflectiveOperationException;
extern const McjClassInfo MCJ_CLS_java_lang_ClassNotFoundException;
extern const McjClassInfo MCJ_CLS_java_lang_NoSuchMethodException;
extern const McjClassInfo MCJ_CLS_java_lang_NoSuchFieldException;
extern const McjClassInfo MCJ_CLS_java_lang_IllegalAccessException;
extern const McjClassInfo MCJ_CLS_java_lang_InstantiationException;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_InvocationTargetException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ExecutionException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_TimeoutException;
extern const McjClassInfo MCJ_CLS_java_nio_file_NoSuchFileException;

// Collections / Util
extern const McjClassInfo MCJ_CLS_java_util_Collection;
extern const McjClassInfo MCJ_CLS_java_util_List;
extern const McjClassInfo MCJ_CLS_java_util_Set;
extern const McjClassInfo MCJ_CLS_java_util_SortedSet;
extern const McjClassInfo MCJ_CLS_java_util_NavigableSet;
extern const McjClassInfo MCJ_CLS_java_util_Queue;
extern const McjClassInfo MCJ_CLS_java_util_Deque;
extern const McjClassInfo MCJ_CLS_java_util_Map;
extern const McjClassInfo MCJ_CLS_java_util_SortedMap;
extern const McjClassInfo MCJ_CLS_java_util_NavigableMap;
extern const McjClassInfo MCJ_CLS_java_util_Map_Entry;
extern const McjClassInfo MCJ_CLS_java_util_Iterator;
extern const McjClassInfo MCJ_CLS_java_util_ListIterator;
extern const McjClassInfo MCJ_CLS_java_util_Comparator;
extern const McjClassInfo MCJ_CLS_java_util_RandomAccess;
extern const McjClassInfo MCJ_CLS_java_util_ArrayList;
extern const McjClassInfo MCJ_CLS_java_util_LinkedList;
extern const McjClassInfo MCJ_CLS_java_util_ArrayDeque;
extern const McjClassInfo MCJ_CLS_java_util_Vector;
extern const McjClassInfo MCJ_CLS_java_util_Stack;
extern const McjClassInfo MCJ_CLS_java_util_PriorityQueue;
extern const McjClassInfo MCJ_CLS_java_util_HashMap;
extern const McjClassInfo MCJ_CLS_java_util_LinkedHashMap;
extern const McjClassInfo MCJ_CLS_java_util_TreeMap;
extern const McjClassInfo MCJ_CLS_java_util_Hashtable;
extern const McjClassInfo MCJ_CLS_java_util_Properties;
extern const McjClassInfo MCJ_CLS_java_util_IdentityHashMap;
extern const McjClassInfo MCJ_CLS_java_util_WeakHashMap;
extern const McjClassInfo MCJ_CLS_java_util_HashSet;
extern const McjClassInfo MCJ_CLS_java_util_LinkedHashSet;
extern const McjClassInfo MCJ_CLS_java_util_TreeSet;
extern const McjClassInfo MCJ_CLS_java_util_AbstractMap_SimpleEntry;
extern const McjClassInfo MCJ_CLS_java_util_Collections;
extern const McjClassInfo MCJ_CLS_java_util_Arrays;
extern const McjClassInfo MCJ_CLS_java_util_Objects;
extern const McjClassInfo MCJ_CLS_java_util_Optional;
extern const McjClassInfo MCJ_CLS_java_util_OptionalInt;
extern const McjClassInfo MCJ_CLS_java_util_OptionalLong;
extern const McjClassInfo MCJ_CLS_java_util_OptionalDouble;
extern const McjClassInfo MCJ_CLS_java_util_Random;
extern const McjClassInfo MCJ_CLS_java_util_BitSet;
extern const McjClassInfo MCJ_CLS_java_util_StringTokenizer;
extern const McjClassInfo MCJ_CLS_java_util_StringJoiner;
extern const McjClassInfo MCJ_CLS_java_util_UUID;
extern const McjClassInfo MCJ_CLS_java_util_Base64;
extern const McjClassInfo MCJ_CLS_java_util_Base64_Encoder;
extern const McjClassInfo MCJ_CLS_java_util_Base64_Decoder;
extern const McjClassInfo MCJ_CLS_java_util_regex_Pattern;
extern const McjClassInfo MCJ_CLS_java_util_regex_Matcher;
extern const McjClassInfo MCJ_CLS_java_util_Scanner;
extern const McjClassInfo MCJ_CLS_java_util_Date;
extern const McjClassInfo MCJ_CLS_java_util_Locale;

// java.util.function
extern const McjClassInfo MCJ_CLS_java_util_function_Function;
extern const McjClassInfo MCJ_CLS_java_util_function_BiFunction;
extern const McjClassInfo MCJ_CLS_java_util_function_Predicate;
extern const McjClassInfo MCJ_CLS_java_util_function_Consumer;
extern const McjClassInfo MCJ_CLS_java_util_function_BiConsumer;
extern const McjClassInfo MCJ_CLS_java_util_function_Supplier;
extern const McjClassInfo MCJ_CLS_java_util_function_UnaryOperator;
extern const McjClassInfo MCJ_CLS_java_util_function_BinaryOperator;

// I/O & NIO
extern const McjClassInfo MCJ_CLS_java_io_InputStream;
extern const McjClassInfo MCJ_CLS_java_io_OutputStream;
extern const McjClassInfo MCJ_CLS_java_io_ByteArrayInputStream;
extern const McjClassInfo MCJ_CLS_java_io_ByteArrayOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_FileInputStream;
extern const McjClassInfo MCJ_CLS_java_io_FileOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_FilterInputStream;
extern const McjClassInfo MCJ_CLS_java_io_FilterOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_BufferedInputStream;
extern const McjClassInfo MCJ_CLS_java_io_BufferedOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_DataInputStream;
extern const McjClassInfo MCJ_CLS_java_io_DataOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_PrintStream;
extern const McjClassInfo MCJ_CLS_java_io_Reader;
extern const McjClassInfo MCJ_CLS_java_io_Writer;
extern const McjClassInfo MCJ_CLS_java_io_InputStreamReader;
extern const McjClassInfo MCJ_CLS_java_io_OutputStreamWriter;
extern const McjClassInfo MCJ_CLS_java_io_BufferedReader;
extern const McjClassInfo MCJ_CLS_java_io_BufferedWriter;
extern const McjClassInfo MCJ_CLS_java_io_StringReader;
extern const McjClassInfo MCJ_CLS_java_io_StringWriter;
extern const McjClassInfo MCJ_CLS_java_io_FileReader;
extern const McjClassInfo MCJ_CLS_java_io_FileWriter;
extern const McjClassInfo MCJ_CLS_java_io_PrintWriter;
extern const McjClassInfo MCJ_CLS_java_io_File;
extern const McjClassInfo MCJ_CLS_java_io_FileDescriptor;
extern const McjClassInfo MCJ_CLS_java_io_SyncFailedException;
extern const McjClassInfo MCJ_CLS_java_lang_Thread_State;
extern const McjClassInfo MCJ_CLS_java_lang_Thread_UncaughtExceptionHandler;
extern const McjClassInfo MCJ_CLS_java_lang_ThreadGroup;
extern const McjClassInfo MCJ_CLS_java_security_KeyStore_LoadStoreParameter;
extern const McjClassInfo MCJ_CLS_java_util_Locale_Builder;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicIntegerFieldUpdater;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicLongFieldUpdater;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicReferenceFieldUpdater;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ThreadFactory;
extern const McjClassInfo MCJ_CLS_java_text_DecimalFormatSymbols;
extern const McjClassInfo MCJ_CLS_java_security_SecureRandom;
extern const McjClassInfo MCJ_CLS_java_security_KeyPair;
extern const McjClassInfo MCJ_CLS_java_security_KeyPairGenerator;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Executor;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_RunnableFuture;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_FutureTask;
extern const McjClassInfo MCJ_CLS_java_io_FilenameFilter;
extern const McjClassInfo MCJ_CLS_java_nio_charset_Charset;
extern const McjClassInfo MCJ_CLS_java_nio_charset_StandardCharsets;
extern const McjClassInfo MCJ_CLS_java_nio_ByteOrder;
extern const McjClassInfo MCJ_CLS_java_nio_Buffer;
extern const McjClassInfo MCJ_CLS_java_nio_ByteBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_CharBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_IntBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_file_Path;
extern const McjClassInfo MCJ_CLS_java_nio_file_Paths;
extern const McjClassInfo MCJ_CLS_java_nio_file_Files;

// Concurrency
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicInteger;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicLong;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicBoolean;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_atomic_AtomicReference;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_locks_ReentrantLock;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_CountDownLatch;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Semaphore;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentHashMap;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_CopyOnWriteArrayList;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_LinkedBlockingQueue;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_TimeUnit;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Callable;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Future;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ExecutorService;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Executors;

// Math & Zip
extern const McjClassInfo MCJ_CLS_java_math_BigInteger;
extern const McjClassInfo MCJ_CLS_java_math_BigDecimal;
extern const McjClassInfo MCJ_CLS_java_math_RoundingMode;
extern const McjClassInfo MCJ_CLS_java_math_MathContext;
extern const McjClassInfo MCJ_CLS_java_util_zip_CRC32;
extern const McjClassInfo MCJ_CLS_java_util_zip_Adler32;
extern const McjClassInfo MCJ_CLS_java_util_zip_Deflater;
extern const McjClassInfo MCJ_CLS_java_util_zip_Inflater;
extern const McjClassInfo MCJ_CLS_java_util_zip_GZIPOutputStream;
extern const McjClassInfo MCJ_CLS_java_util_zip_GZIPInputStream;
extern const McjClassInfo MCJ_CLS_java_util_zip_ZipEntry;
extern const McjClassInfo MCJ_CLS_java_util_zip_ZipInputStream;
extern const McjClassInfo MCJ_CLS_java_util_zip_ZipOutputStream;

// Reflect & Invoke
extern const McjClassInfo MCJ_CLS_java_lang_reflect_AccessibleObject;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Field;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Proxy;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_InvocationHandler;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Method;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Constructor;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Array;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Modifier;
extern const McjClassInfo MCJ_CLS_java_lang_invoke_MethodType;
extern const McjClassInfo MCJ_CLS_java_lang_invoke_MethodHandle;
extern const McjClassInfo MCJ_CLS_java_lang_invoke_MethodHandles;
extern const McjClassInfo MCJ_CLS_java_lang_invoke_MethodHandles_Lookup;
extern const McjClassInfo MCJ_CLS_java_lang_Package;
extern const McjClassInfo MCJ_CLS_java_io_UTFDataFormatException;
extern const McjClassInfo MCJ_CLS_java_io_ObjectStreamClass;
extern const McjClassInfo MCJ_CLS_java_lang_ref_Reference;
extern const McjClassInfo MCJ_CLS_java_lang_ref_WeakReference;
extern const McjClassInfo MCJ_CLS_java_lang_ref_SoftReference;
extern const McjClassInfo MCJ_CLS_java_lang_ref_PhantomReference;
extern const McjClassInfo MCJ_CLS_java_lang_ref_ReferenceQueue;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_CyclicBarrier;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_BrokenBarrierException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_PriorityBlockingQueue;
extern const McjClassInfo MCJ_CLS_java_util_EnumSet;
extern const McjClassInfo MCJ_CLS_java_util_stream_Stream;
extern const McjClassInfo MCJ_CLS_java_util_stream_IntStream;
extern const McjClassInfo MCJ_CLS_java_util_stream_Collectors;
extern const McjClassInfo MCJ_CLS_java_util_stream_Collector;
extern const McjClassInfo MCJ_CLS_java_nio_InvalidMarkException;
extern const McjClassInfo MCJ_CLS_java_lang_System_Logger;
extern const McjClassInfo MCJ_CLS_java_lang_System_Logger_Level;
extern const McjClassInfo MCJ_CLS_java_io_ObjectStreamField;
extern const McjClassInfo MCJ_CLS_java_nio_ShortBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_LongBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_FloatBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_DoubleBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_charset_CharsetDecoder;
extern const McjClassInfo MCJ_CLS_java_nio_charset_CharsetEncoder;
extern const McjClassInfo MCJ_CLS_java_nio_charset_CodingErrorAction;
extern const McjClassInfo MCJ_CLS_java_nio_charset_CoderResult;
extern const McjClassInfo MCJ_CLS_java_nio_charset_CharacterCodingException;
extern const McjClassInfo MCJ_CLS_java_nio_charset_MalformedInputException;
extern const McjClassInfo MCJ_CLS_java_nio_charset_UnmappableCharacterException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_locks_Lock;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_locks_ReadWriteLock;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock;
extern const McjClassInfo MCJ_CLS_java_lang_Character_UnicodeBlock;
extern const McjClassInfo MCJ_CLS_java_util_regex_MatchResult;
extern const McjClassInfo MCJ_CLS_java_util_stream_Collector_Characteristics;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ArrayBlockingQueue;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_LinkedBlockingDeque;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_LinkedTransferQueue;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_SynchronousQueue;
extern const McjClassInfo MCJ_CLS_java_util_Enumeration;
extern const McjClassInfo MCJ_CLS_java_net_URLDecoder;
extern const McjClassInfo MCJ_CLS_java_util_EnumMap;
extern const McjClassInfo MCJ_CLS_java_util_AbstractCollection;
extern const McjClassInfo MCJ_CLS_java_util_AbstractList;
extern const McjClassInfo MCJ_CLS_java_util_AbstractSet;
extern const McjClassInfo MCJ_CLS_java_util_AbstractQueue;
extern const McjClassInfo MCJ_CLS_java_util_AbstractMap;
extern const McjClassInfo MCJ_CLS_java_lang_annotation_Annotation;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_Type;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentMap;
extern const McjClassInfo MCJ_CLS_java_io_Console;
extern const McjClassInfo MCJ_CLS_java_io_PushbackInputStream;
extern const McjClassInfo MCJ_CLS_java_io_CharArrayReader;
extern const McjClassInfo MCJ_CLS_java_io_PushbackReader;
extern const McjClassInfo MCJ_CLS_java_io_CharArrayWriter;
extern const McjClassInfo MCJ_CLS_java_io_RandomAccessFile;
extern const McjClassInfo MCJ_CLS_java_lang_SecurityManager;
extern const McjClassInfo MCJ_CLS_java_net_URL;
extern const McjClassInfo MCJ_CLS_java_nio_channels_FileChannel;
extern const McjClassInfo MCJ_CLS_java_nio_file_StandardCopyOption;
extern const McjClassInfo MCJ_CLS_java_nio_file_CopyOption;
extern const McjClassInfo MCJ_CLS_java_nio_file_LinkOption;
extern const McjClassInfo MCJ_CLS_java_text_MessageFormat;
extern const McjClassInfo MCJ_CLS_java_time_Instant;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_Phaser;
extern const McjClassInfo MCJ_CLS_java_util_jar_Manifest;
extern const McjClassInfo MCJ_CLS_java_util_jar_Attributes;
extern const McjClassInfo MCJ_CLS_java_util_jar_Attributes_Name;
extern const McjClassInfo MCJ_CLS_java_util_logging_Logger;
extern const McjClassInfo MCJ_CLS_java_util_logging_Level;
extern const McjClassInfo MCJ_CLS_java_util_stream_LongStream;
extern const McjClassInfo MCJ_CLS_java_security_GeneralSecurityException;
extern const McjClassInfo MCJ_CLS_java_security_DigestException;
extern const McjClassInfo MCJ_CLS_java_security_InvalidAlgorithmParameterException;
extern const McjClassInfo MCJ_CLS_java_security_InvalidKeyException;
extern const McjClassInfo MCJ_CLS_java_security_KeyStoreException;
extern const McjClassInfo MCJ_CLS_java_security_NoSuchAlgorithmException;
extern const McjClassInfo MCJ_CLS_java_security_NoSuchProviderException;
extern const McjClassInfo MCJ_CLS_java_security_SignatureException;
extern const McjClassInfo MCJ_CLS_java_security_UnrecoverableKeyException;
extern const McjClassInfo MCJ_CLS_java_security_AccessController;
extern const McjClassInfo MCJ_CLS_java_security_PrivilegedAction;
extern const McjClassInfo MCJ_CLS_java_security_Key;
extern const McjClassInfo MCJ_CLS_java_security_PublicKey;
extern const McjClassInfo MCJ_CLS_java_security_PrivateKey;
extern const McjClassInfo MCJ_CLS_java_security_Principal;
extern const McjClassInfo MCJ_CLS_java_security_Provider;
extern const McjClassInfo MCJ_CLS_java_security_Security;
extern const McjClassInfo MCJ_CLS_java_security_MessageDigest;
extern const McjClassInfo MCJ_CLS_java_security_Signature;
extern const McjClassInfo MCJ_CLS_java_security_KeyFactory;
extern const McjClassInfo MCJ_CLS_java_security_KeyStore;
extern const McjClassInfo MCJ_CLS_java_security_cert_Certificate;
extern const McjClassInfo MCJ_CLS_java_security_cert_X509Certificate;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateFactory;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateException;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateEncodingException;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateExpiredException;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateNotYetValidException;
extern const McjClassInfo MCJ_CLS_java_security_cert_CertificateParsingException;
extern const McjClassInfo MCJ_CLS_java_security_interfaces_RSAKey;
extern const McjClassInfo MCJ_CLS_java_security_interfaces_ECKey;
extern const McjClassInfo MCJ_CLS_java_security_interfaces_DSAKey;
extern const McjClassInfo MCJ_CLS_java_security_interfaces_DSAParams;
extern const McjClassInfo MCJ_CLS_java_security_spec_KeySpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_AlgorithmParameterSpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_EncodedKeySpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_PKCS8EncodedKeySpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_X509EncodedKeySpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_MGF1ParameterSpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_PSSParameterSpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_ECParameterSpec;
extern const McjClassInfo MCJ_CLS_java_security_spec_InvalidKeySpecException;
extern const McjClassInfo MCJ_CLS_javax_security_auth_x500_X500Principal;
extern const McjClassInfo MCJ_CLS_javax_crypto_SecretKey;
extern const McjClassInfo MCJ_CLS_javax_crypto_SecretKeyFactory;
extern const McjClassInfo MCJ_CLS_javax_crypto_EncryptedPrivateKeyInfo;
extern const McjClassInfo MCJ_CLS_javax_crypto_spec_PBEKeySpec;
extern const McjClassInfo MCJ_CLS_org_conscrypt_NativeCrypto;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ThreadPoolExecutor;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ThreadPoolExecutor_CallerRunsPolicy;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_RejectedExecutionHandler;
extern const McjClassInfo MCJ_CLS_java_io_ObjectOutputStream;
extern const McjClassInfo MCJ_CLS_java_io_UncheckedIOException;
extern const McjClassInfo MCJ_CLS_java_lang_InternalError;
extern const McjClassInfo MCJ_CLS_java_lang_TypeNotPresentException;
extern const McjClassInfo MCJ_CLS_java_lang_reflect_GenericSignatureFormatError;
extern const McjClassInfo MCJ_CLS_java_lang_annotation_RetentionPolicy;
extern const McjClassInfo MCJ_CLS_java_net_URI;
extern const McjClassInfo MCJ_CLS_java_nio_MappedByteBuffer;
extern const McjClassInfo MCJ_CLS_java_nio_channels_FileChannel_MapMode;
extern const McjClassInfo MCJ_CLS_java_nio_file_FileSystem;
extern const McjClassInfo MCJ_CLS_java_nio_file_FileSystems;
extern const McjClassInfo MCJ_CLS_java_nio_file_FileSystemException;
extern const McjClassInfo MCJ_CLS_java_nio_file_OpenOption;
extern const McjClassInfo MCJ_CLS_java_nio_file_StandardOpenOption;
extern const McjClassInfo MCJ_CLS_java_nio_file_FileVisitOption;
extern const McjClassInfo MCJ_CLS_java_nio_file_FileVisitResult;
extern const McjClassInfo MCJ_CLS_java_security_PrivilegedExceptionAction;
extern const McjClassInfo MCJ_CLS_java_util_AbstractMap_SimpleImmutableEntry;
extern const McjClassInfo MCJ_CLS_java_util_AbstractSequentialList;
extern const McjClassInfo MCJ_CLS_java_util_ServiceLoader;
extern const McjClassInfo MCJ_CLS_java_util_Spliterator;
extern const McjClassInfo MCJ_CLS_java_util_Spliterator_OfInt;
extern const McjClassInfo MCJ_CLS_java_util_Spliterators;
extern const McjClassInfo MCJ_CLS_java_util_Spliterators_AbstractSpliterator;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentHashMap_KeySetView;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ForkJoinPool;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_AbstractExecutorService;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_CancellationException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_RejectedExecutionException;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentLinkedDeque;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_ConcurrentSkipListSet;
extern const McjClassInfo MCJ_CLS_java_util_concurrent_locks_AbstractOwnableSynchronizer;
extern const McjClassInfo MCJ_CLS_java_util_stream_BaseStream;
extern const McjClassInfo MCJ_CLS_java_util_stream_StreamSupport;
extern const McjClassInfo MCJ_CLS_java_util_zip_ZipFile;
extern const McjClassInfo MCJ_CLS_javax_xml_stream_XMLInputFactory;
extern const McjClassInfo MCJ_CLS_javax_xml_stream_XMLStreamReader;
extern const McjClassInfo MCJ_CLS_sun_misc_Unsafe;

// ---------------------------------------------------------------------------
// 11. Core Inheritable Java Object Structs
// ---------------------------------------------------------------------------

// Inline-tail (non-owning) or malloc-owned UTF-16 backing for McjString.
// Length (bits 0..29, up to 1,073,741,823 code units), heap ownership (bit 30), and
// cached-hash readiness (bit 31, release/acquire) share one uint32_t so McjString stays 40 B.
struct McjStringStorage {
    static constexpr uint32_t kLenMask = 0x3FFFFFFFu;
    static constexpr uint32_t kOwnsHeap = 1u << 30;
    static constexpr uint32_t kHashComputed = 1u << 31;
    static constexpr size_t kMaxLen = kLenMask;
    static constexpr char16_t kEmpty[1] = { u'\0' };
    static constexpr size_t npos = std::u16string_view::npos;

    char16_t* ptr = const_cast<char16_t*>(kEmpty);
    uint32_t len_flags = 0;

    McjStringStorage() noexcept = default;
    McjStringStorage(char16_t* p, uint32_t len, bool owns) noexcept
        : ptr(p ? p : const_cast<char16_t*>(kEmpty)),
          len_flags((len & kLenMask) | (owns ? kOwnsHeap : 0u)) {}
    template <size_t N>
    McjStringStorage(const char16_t (&lit)[N]) noexcept
        : ptr(N > 1 ? const_cast<char16_t*>(lit) : const_cast<char16_t*>(kEmpty)),
          len_flags(static_cast<uint32_t>(N > 1 ? N - 1 : 0)) {}
    McjStringStorage(const McjStringStorage& o) {
        size_t n = o.size();
        if (n > 0) {
            auto* p = static_cast<char16_t*>(std::malloc(n * sizeof(char16_t)));
            if (!p) mcj_throw_oom("string allocation failed");
            std::memcpy(p, o.ptr, n * sizeof(char16_t));
            ptr = p;
            len_flags = static_cast<uint32_t>(n) | kOwnsHeap;
        }
    }
    McjStringStorage& operator=(const McjStringStorage& o) {
        if (this != &o) assign_copy(o.ptr, o.size());
        return *this;
    }
    McjStringStorage& operator=(std::u16string_view sv) {
        assign_copy(sv.data(), sv.size());
        return *this;
    }
    ~McjStringStorage() noexcept {
        if ((__atomic_load_n(&len_flags, __ATOMIC_RELAXED) & kOwnsHeap) && ptr) std::free(ptr);
    }

    void assign_copy(const char16_t* src, size_t n) {
        if (n > kMaxLen) mcj_throw_oom("Required length exceeds implementation limit");
        char16_t* np = const_cast<char16_t*>(kEmpty);
        uint32_t nf = 0;
        if (n > 0) {
#if MCJ_GC_MODE == 0
            np = static_cast<char16_t*>(mcj_tlab_alloc(n * sizeof(char16_t), 8));
            std::memcpy(np, src, n * sizeof(char16_t));
            nf = static_cast<uint32_t>(n);
#else
            np = static_cast<char16_t*>(std::malloc(n * sizeof(char16_t)));
            if (!np) mcj_throw_oom("string allocation failed");
            std::memcpy(np, src, n * sizeof(char16_t));
            nf = static_cast<uint32_t>(n) | kOwnsHeap;
#endif
        }
        char16_t* old = ptr;
        bool had = owns_heap();
        {
            McjGcDeferGuard _gd;
            ptr = np;
            __atomic_store_n(&len_flags, nf, __ATOMIC_RELAXED);
        }
        if (had && old) std::free(old);
    }
    void clear() noexcept {
        char16_t* old = ptr;
        bool had = owns_heap();
        {
            McjGcDeferGuard _gd;
            ptr = const_cast<char16_t*>(kEmpty);
            __atomic_store_n(&len_flags, 0u, __ATOMIC_RELAXED);
        }
        if (had && old) std::free(old);
    }
    char16_t* raw_mut() noexcept { return ptr; }
    const char16_t* data() const noexcept { return ptr; }
    size_t size() const noexcept { return __atomic_load_n(&len_flags, __ATOMIC_RELAXED) & kLenMask; }
    size_t length() const noexcept { return size(); }
    bool empty() const noexcept { return size() == 0; }
    bool owns_heap() const noexcept { return (__atomic_load_n(&len_flags, __ATOMIC_RELAXED) & kOwnsHeap) != 0u; }
    bool hash_ready() const noexcept { return (__atomic_load_n(&len_flags, __ATOMIC_ACQUIRE) & kHashComputed) != 0u; }
    void mark_hash_ready() noexcept { __atomic_fetch_or(&len_flags, kHashComputed, __ATOMIC_RELEASE); }
    void clear_hash_ready() noexcept { __atomic_fetch_and(&len_flags, ~kHashComputed, __ATOMIC_RELAXED); }
    char16_t operator[](size_t i) const noexcept { return ptr[i]; }
    char16_t front() const noexcept { return ptr[0]; }
    char16_t back() const noexcept { return ptr[size() - 1]; }
    const char16_t* begin() const noexcept { return ptr; }
    const char16_t* end() const noexcept { return ptr + size(); }
    std::u16string_view view() const noexcept { return {ptr, size()}; }
    operator std::u16string_view() const noexcept { return {ptr, size()}; }
    operator std::u16string() const { return std::u16string(ptr, size()); }
    bool operator==(const McjStringStorage& o) const noexcept {
        size_t n = size();
        return n == o.size() && (n == 0 || std::memcmp(ptr, o.ptr, n * sizeof(char16_t)) == 0);
    }
    bool operator==(std::u16string_view sv) const noexcept { return view() == sv; }
    size_t find(std::u16string_view sv, size_t pos = 0) const noexcept { return view().find(sv, pos); }
    size_t find(const char16_t* s, size_t pos, size_t count) const noexcept { return view().find(s, pos, count); }
    size_t find(char16_t c, size_t pos = 0) const noexcept { return view().find(c, pos); }
    size_t rfind(std::u16string_view sv, size_t pos = npos) const noexcept { return view().rfind(sv, pos); }
    size_t rfind(const char16_t* s, size_t pos, size_t count) const noexcept { return view().rfind(s, pos, count); }
    size_t rfind(char16_t c, size_t pos = npos) const noexcept { return view().rfind(c, pos); }
    std::u16string substr(size_t pos, size_t n = npos) const {
        auto sv = view().substr(pos, n);
        return std::u16string(sv.data(), sv.size());
    }
    int compare(size_t pos, size_t n, std::u16string_view sv) const { return view().compare(pos, n, sv); }
    int compare(std::u16string_view sv) const noexcept { return view().compare(sv); }
};

// True UTF-16 java.lang.String (40 B header; stays a GC leaf with no outgoing GC pointers).
struct McjString : McjObj {
    [[no_unique_address]] McjStringStorage data;
    mutable int32_t cached_hash = 0;

    McjString() noexcept : McjObj(&MCJ_CLS_java_lang_String) {}
    McjString(char16_t* p, uint32_t len, bool owns_heap) noexcept
        : McjObj(&MCJ_CLS_java_lang_String), data(p, len, owns_heap) {}
    explicit McjString(std::u16string_view sv) : McjObj(&MCJ_CLS_java_lang_String) {
        if (!sv.empty()) data.assign_copy(sv.data(), sv.size());
    }

    int32_t length() const noexcept { return static_cast<int32_t>(data.size()); }
    bool gc_needs_dtor() const noexcept { return data.owns_heap(); }
    std::string to_utf8() const;

    McjString* j_toString() override { return this; }
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
    int32_t j_charSequenceLength() override { return length(); }
    uint16_t j_charSequenceCharAt(int32_t idx) override;
};
static_assert(sizeof(McjString) == sizeof(McjObj) + 16u, "McjString must be 40 bytes");

// String creation / formatting helpers
McjString* mcj_str_literal(const char* mutf8, size_t len);
McjString* mcj_str_from_mutf8(const char* mutf8, size_t len);
McjString* mcj_str_from_utf8(const char* utf8, size_t len);
McjString* mcj_str_from_utf8(std::string_view sv);
McjString* mcj_str_from_utf16(const uint16_t* data, size_t len);
McjString* mcj_str_from_u16(std::u16string s);
McjString* mcj_str_intern(McjString* s);
McjString* mcj_str_concat(McjString* const* parts, int32_t n);
std::string mcj_obj_to_utf8(McjObj* obj);

McjString* mcj_val_str_i(int32_t v);
McjString* mcj_val_str_j(int64_t v);
McjString* mcj_val_str_f(float v);
McjString* mcj_val_str_d(double v);
McjString* mcj_val_str_z(int32_t v);
McjString* mcj_val_str_c(int32_t v);
McjString* mcj_val_str_b(int32_t v);
McjString* mcj_val_str_s(int32_t v);
McjString* mcj_val_str_r(McjObj* o);

// GC-managed, trivially destructible UTF-16 buffer for StringBuilder/StringBuffer (32 B,
// 12 UTF-16 chars inline, GC-leaf McjCharArray backing on growth -> zero GC dtors).
// Must only be embedded at McjStringBuilder::buf (offset sizeof(McjObj)).
struct McjSbBuf {
    static constexpr uint32_t kInlineCap = 12u;
    struct Heap {
        McjObj* backing;
        char16_t* ptr;
        uint32_t cap;
    };
    union {
        Heap heap_;
        char16_t inl_[kInlineCap];
    };
    uint32_t len_ = 0u;
    bool is_heap_ = false;

    McjSbBuf() noexcept { inl_[0] = u'\0'; }

    char16_t* data() noexcept { return is_heap_ ? heap_.ptr : inl_; }
    const char16_t* data() const noexcept { return is_heap_ ? heap_.ptr : inl_; }
    size_t size() const noexcept { return len_; }
    size_t length() const noexcept { return len_; }
    bool empty() const noexcept { return len_ == 0u; }
    size_t capacity() const noexcept { return is_heap_ ? heap_.cap : kInlineCap; }
    char16_t& operator[](size_t i) noexcept { return data()[i]; }
    const char16_t& operator[](size_t i) const noexcept { return data()[i]; }
    char16_t* begin() noexcept { return data(); }
    char16_t* end() noexcept { return data() + len_; }
    const char16_t* begin() const noexcept { return data(); }
    const char16_t* end() const noexcept { return data() + len_; }
    void clear() noexcept { len_ = 0u; }

    void reserve_slow(size_t min_cap);
    void shrink_to_fit();

    void reserve(size_t min_cap) {
        if (min_cap > capacity()) [[unlikely]] reserve_slow(min_cap);
    }
    void resize(size_t new_len, char16_t fill = u'\0') {
        if (new_len > len_) {
            reserve(new_len);
            char16_t* p = data();
            for (size_t i = len_; i < new_len; ++i) p[i] = fill;
        }
        len_ = static_cast<uint32_t>(new_len);
    }
    void push_back(char16_t ch) {
        uint32_t n = len_;
        if (n >= capacity()) [[unlikely]] reserve_slow(static_cast<size_t>(n) + 1u);
        data()[n] = ch;
        len_ = n + 1u;
    }
    void append(const char16_t* src, size_t n) {
        if (n == 0u) return;
        const char16_t* cur = data();
        if (src >= cur && src < cur + len_) {
            std::u16string tmp(src, n);
            append(tmp.data(), tmp.size());
            return;
        }
        if (n > static_cast<size_t>(INT32_MAX) - len_) mcj_throw_oom("Required length exceeds implementation limit");
        reserve(static_cast<size_t>(len_) + n);
        std::memcpy(data() + len_, src, n * sizeof(char16_t));
        len_ += static_cast<uint32_t>(n);
    }
    void append(size_t count, char16_t ch) {
        if (count == 0u) return;
        if (count > static_cast<size_t>(INT32_MAX) - len_) mcj_throw_oom("Required length exceeds implementation limit");
        reserve(static_cast<size_t>(len_) + count);
        char16_t* dst = data() + len_;
        for (size_t i = 0; i < count; ++i) dst[i] = ch;
        len_ += static_cast<uint32_t>(count);
    }
    void append(std::u16string_view sv) { append(sv.data(), sv.size()); }
    void append(const std::u16string& s, size_t subpos, size_t sublen) {
        append(s.data() + subpos, sublen);
    }
    void assign(const char16_t* src, size_t n) {
        const char16_t* cur = data();
        if (n > 0u && src >= cur && src < cur + len_) {
            std::memmove(data(), src, n * sizeof(char16_t));
            len_ = static_cast<uint32_t>(n);
            return;
        }
        len_ = 0u;
        if (n > 0u) {
            reserve(n);
            std::memcpy(data(), src, n * sizeof(char16_t));
            len_ = static_cast<uint32_t>(n);
        }
    }
    void insert(size_t pos, const char16_t* src, size_t n) {
        if (n == 0u) return;
        const char16_t* cur = data();
        if (src >= cur && src < cur + len_) {
            std::u16string tmp(src, n);
            insert(pos, tmp.data(), tmp.size());
            return;
        }
        if (n > static_cast<size_t>(INT32_MAX) - len_) mcj_throw_oom("Required length exceeds implementation limit");
        reserve(static_cast<size_t>(len_) + n);
        char16_t* p = data();
        if (pos < len_) std::memmove(p + pos + n, p + pos, (len_ - pos) * sizeof(char16_t));
        std::memcpy(p + pos, src, n * sizeof(char16_t));
        len_ += static_cast<uint32_t>(n);
    }
    void insert(size_t pos, std::u16string_view sv) { insert(pos, sv.data(), sv.size()); }
    void insert(size_t pos, const std::u16string& s, size_t subpos, size_t sublen) {
        insert(pos, s.data() + subpos, sublen);
    }
    void erase(size_t pos, size_t count) noexcept {
        if (pos >= len_ || count == 0u) return;
        if (count > len_ - pos) count = len_ - pos;
        char16_t* p = data();
        size_t tail = len_ - pos - count;
        if (tail > 0u) std::memmove(p + pos, p + pos + count, tail * sizeof(char16_t));
        len_ -= static_cast<uint32_t>(count);
    }
    void replace(size_t pos, size_t count, const char16_t* src, size_t n) {
        if (count > len_ - pos) count = len_ - pos;
        const char16_t* cur = data();
        if (n > 0u && src >= cur && src < cur + len_) {
            std::u16string tmp(src, n);
            replace(pos, count, tmp.data(), tmp.size());
            return;
        }
        if (n > count) {
            size_t add = n - count;
            if (add > static_cast<size_t>(INT32_MAX) - len_) mcj_throw_oom("Required length exceeds implementation limit");
            reserve(static_cast<size_t>(len_) + add);
        }
        char16_t* p = data();
        size_t tail = len_ - pos - count;
        if (tail > 0u && n != count) std::memmove(p + pos + n, p + pos + count, tail * sizeof(char16_t));
        if (n > 0u) std::memcpy(p + pos, src, n * sizeof(char16_t));
        len_ = static_cast<uint32_t>(len_ - count + n);
    }
    std::u16string_view view() const noexcept { return {data(), len_}; }
    size_t find(std::u16string_view needle, size_t pos = 0u) const noexcept { return view().find(needle, pos); }
    size_t rfind(std::u16string_view needle, size_t pos = std::u16string_view::npos) const noexcept { return view().rfind(needle, pos); }
    operator std::u16string_view() const noexcept { return view(); }
    operator std::u16string() const { return std::u16string(data(), len_); }
};

// StringBuilder & StringBuffer (true UTF-16)
struct McjStringBuilder : McjObj {
    McjSbBuf buf;
    explicit McjStringBuilder(const McjClassInfo* k = &MCJ_CLS_java_lang_StringBuilder) noexcept
        : McjObj(k) {}
    bool gc_needs_dtor() const noexcept { return false; }
    McjString* j_toString() override;
    int32_t j_charSequenceLength() override { return static_cast<int32_t>(buf.size()); }
    uint16_t j_charSequenceCharAt(int32_t idx) override;
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjStringBuffer : McjStringBuilder {
    McjStringBuffer() : McjStringBuilder(&MCJ_CLS_java_lang_StringBuffer) {}
};

// Arrays
struct McjArrayBase : McjObj {
    int32_t length = 0;
    McjArrayBase(const McjClassInfo* k, int32_t len) noexcept : McjObj(k), length(len) {}
    McjObj* j_clone() override;
};

#if MCJ_GC_MODE == 0
// TLAB-backed zero-malloc fixed-size array buffer for McjPrimArray/McjObjArray in --gc=none mode.
template <typename T>
struct McjArrayStorage {
    static_assert(std::is_trivially_copyable_v<T>, "McjArrayStorage requires trivially copyable element");
    using value_type = T;
    using size_type = size_t;
    using iterator = T*;
    using const_iterator = const T*;
    T* ptr = nullptr;
    size_t count = 0;

    McjArrayStorage() = default;
    explicit McjArrayStorage(size_t n) : ptr(nullptr), count(n) {
        if (n > 0) {
            if (n > SIZE_MAX / sizeof(T)) mcj_throw_oom("array size overflow");
            size_t bytes = n * sizeof(T);
            ptr = static_cast<T*>(mcj_tlab_alloc(bytes, 16));
            std::memset(ptr, 0, bytes);
        }
    }
    McjArrayStorage(size_t n, const T& val) : McjArrayStorage(n) {
        if (val != T{}) {
            for (size_t i = 0; i < n; ++i) ptr[i] = val;
        }
    }
    McjArrayStorage(const McjArrayStorage& o) : ptr(nullptr), count(o.count) {
        if (count > 0) {
            size_t bytes = count * sizeof(T);
            ptr = static_cast<T*>(mcj_tlab_alloc(bytes, 16));
            std::memcpy(ptr, o.ptr, bytes);
        }
    }
    McjArrayStorage(McjArrayStorage&& o) noexcept : ptr(o.ptr), count(o.count) {
        o.ptr = nullptr;
        o.count = 0;
    }
    McjArrayStorage& operator=(const McjArrayStorage& o) {
        if (this == &o) return *this;
        count = o.count;
        if (count > 0) {
            size_t bytes = count * sizeof(T);
            ptr = static_cast<T*>(mcj_tlab_alloc(bytes, 16));
            std::memcpy(ptr, o.ptr, bytes);
        } else {
            ptr = nullptr;
        }
        return *this;
    }
    McjArrayStorage& operator=(McjArrayStorage&& o) noexcept {
        if (this == &o) return *this;
        ptr = o.ptr;
        count = o.count;
        o.ptr = nullptr;
        o.count = 0;
        return *this;
    }
    McjArrayStorage& operator=(const std::vector<T>& v) {
        count = v.size();
        if (count > 0) {
            size_t bytes = count * sizeof(T);
            ptr = static_cast<T*>(mcj_tlab_alloc(bytes, 16));
            std::memcpy(ptr, v.data(), bytes);
        } else {
            ptr = nullptr;
        }
        return *this;
    }
    McjArrayStorage& operator=(std::initializer_list<T> il) {
        count = il.size();
        if (count > 0) {
            size_t bytes = count * sizeof(T);
            ptr = static_cast<T*>(mcj_tlab_alloc(bytes, 16));
            std::memcpy(ptr, il.begin(), bytes);
        } else {
            ptr = nullptr;
        }
        return *this;
    }
    operator std::vector<T>() const { return std::vector<T>(ptr, ptr + count); }
    T* data() noexcept { return ptr; }
    const T* data() const noexcept { return ptr; }
    size_t size() const noexcept { return count; }
    bool empty() const noexcept { return count == 0; }
    T* begin() noexcept { return ptr; }
    T* end() noexcept { return ptr + count; }
    const T* begin() const noexcept { return ptr; }
    const T* end() const noexcept { return ptr + count; }
    T& operator[](size_t i) noexcept { return ptr[i]; }
    const T& operator[](size_t i) const noexcept { return ptr[i]; }
    bool operator==(const McjArrayStorage& o) const noexcept {
        if (count != o.count) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!(ptr[i] == o.ptr[i])) return false;
        }
        return true;
    }
};
#else
// Inline-tail (non-owning) or heap-owned fixed-size array buffer for --gc=stw.
// Heap-allocated Java arrays <= 8128 B or > 65536 B store elements inline right after the
// 64 B array header (owns_heap = false, zero malloc/free/dtor_bits). Medium arrays
// (8129..65536 B) and stack/new-allocated arrays own a calloc'd buffer freed in ~McjArrayStorage.
template <typename T>
struct McjArrayStorage {
    static_assert(std::is_trivially_copyable_v<T>, "McjArrayStorage requires trivially copyable element");
    using value_type = T;
    using size_type = size_t;
    using iterator = T*;
    using const_iterator = const T*;
    T* ptr = nullptr;
    size_t count = 0;
    bool owns_heap = false;

    McjArrayStorage() noexcept = default;
    McjArrayStorage(T* inline_ptr, size_t n) noexcept
        : ptr(inline_ptr), count(n), owns_heap(false) {}
    explicit McjArrayStorage(size_t n) : ptr(nullptr), count(n), owns_heap(false) {
        if (n > 0) {
            if (n > SIZE_MAX / sizeof(T)) mcj_throw_oom("array size overflow");
            ptr = static_cast<T*>(std::calloc(n, sizeof(T)));
            if (!ptr) mcj_throw_oom("array allocation failed");
            owns_heap = true;
        }
    }
    McjArrayStorage(size_t n, const T& val) : McjArrayStorage(n) {
        if (val != T{}) {
            for (size_t i = 0; i < n; ++i) ptr[i] = val;
        }
    }
    McjArrayStorage(const McjArrayStorage& o) : ptr(nullptr), count(o.count), owns_heap(false) {
        if (count > 0) {
            ptr = static_cast<T*>(std::malloc(count * sizeof(T)));
            if (!ptr) mcj_throw_oom("array copy failed");
            std::memcpy(ptr, o.ptr, count * sizeof(T));
            owns_heap = true;
        }
    }
    McjArrayStorage(McjArrayStorage&& o) noexcept
        : ptr(o.ptr), count(o.count), owns_heap(o.owns_heap) {
        o.ptr = nullptr;
        o.count = 0;
        o.owns_heap = false;
    }
    ~McjArrayStorage() noexcept {
        if (owns_heap && ptr) std::free(ptr);
    }

    void assign_raw(const T* src, size_t n) {
        if (n == count) {
            if (n > 0 && ptr != src) {
                if constexpr (std::is_same_v<T, McjObj*>) {
                    McjGcDeferGuard _gd;
                    std::memcpy(ptr, src, n * sizeof(T));
                } else {
                    std::memcpy(ptr, src, n * sizeof(T));
                }
            }
            return;
        }
        T* np = nullptr;
        if (n > 0) {
            if (n > SIZE_MAX / sizeof(T)) mcj_throw_oom("array size overflow");
            np = static_cast<T*>(std::malloc(n * sizeof(T)));
            if (!np) mcj_throw_oom("array allocation failed");
            std::memcpy(np, src, n * sizeof(T));
        }
        T* old = ptr;
        bool had = owns_heap;
        {
            McjGcDeferGuard _gd;
            ptr = np;
            count = n;
            owns_heap = (n > 0);
        }
        if (had && old) std::free(old);
        if (owns_heap && !had) {
            mcj_gc_mark_needs_dtor(reinterpret_cast<McjObj*>(
                reinterpret_cast<uint8_t*>(this) - sizeof(McjArrayBase)));
        }
    }

    McjArrayStorage& operator=(const McjArrayStorage& o) {
        if (this != &o) assign_raw(o.ptr, o.count);
        return *this;
    }
    McjArrayStorage& operator=(McjArrayStorage&& o) {
        if (this != &o) {
            if (o.count == count) {
                assign_raw(o.ptr, o.count);
                if (o.owns_heap && o.ptr) std::free(o.ptr);
                o.ptr = nullptr;
                o.count = 0;
                o.owns_heap = false;
            } else {
                assign_raw(o.ptr, o.count);
            }
        }
        return *this;
    }
    McjArrayStorage& operator=(const std::vector<T>& v) {
        assign_raw(v.data(), v.size());
        return *this;
    }
    McjArrayStorage& operator=(std::initializer_list<T> il) {
        assign_raw(il.begin(), il.size());
        return *this;
    }
    operator std::vector<T>() const {
        return (ptr && count > 0) ? std::vector<T>(ptr, ptr + count) : std::vector<T>();
    }
    T* data() noexcept { return ptr; }
    const T* data() const noexcept { return ptr; }
    size_t size() const noexcept { return count; }
    bool empty() const noexcept { return count == 0; }
    T* begin() noexcept { return ptr; }
    T* end() noexcept { return ptr + count; }
    const T* begin() const noexcept { return ptr; }
    const T* end() const noexcept { return ptr + count; }
    T& operator[](size_t i) noexcept { return ptr[i]; }
    const T& operator[](size_t i) const noexcept { return ptr[i]; }
    bool operator==(const McjArrayStorage& o) const noexcept {
        if (count != o.count) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!(ptr[i] == o.ptr[i])) return false;
        }
        return true;
    }
};
#endif

template <typename T>
struct McjPrimArray : McjArrayBase {
    McjArrayStorage<T> elems;
    McjPrimArray(const McjClassInfo* k, int32_t len)
        : McjArrayBase(k, len), elems(len > 0 ? static_cast<size_t>(len) : 0) {}
#if MCJ_GC_MODE != 0
    McjPrimArray(const McjClassInfo* k, int32_t len, T* inline_ptr) noexcept
        : McjArrayBase(k, len), elems(inline_ptr, len > 0 ? static_cast<size_t>(len) : 0) {}
#endif
};

using McjBoolArray   = McjPrimArray<int8_t>;
using McjByteArray   = McjPrimArray<int8_t>;
using McjCharArray   = McjPrimArray<uint16_t>;
using McjShortArray  = McjPrimArray<int16_t>;
using McjIntArray    = McjPrimArray<int32_t>;
using McjLongArray   = McjPrimArray<int64_t>;
using McjFloatArray  = McjPrimArray<float>;
using McjDoubleArray = McjPrimArray<double>;

struct McjObjArray : McjArrayBase {
    McjArrayStorage<McjObj*> elems;
    McjObjArray(const McjClassInfo* arr_cls, int32_t len)
        : McjArrayBase(arr_cls, len), elems(len > 0 ? static_cast<size_t>(len) : 0, nullptr) {}
#if MCJ_GC_MODE != 0
    McjObjArray(const McjClassInfo* arr_cls, int32_t len, McjObj** inline_ptr) noexcept
        : McjArrayBase(arr_cls, len), elems(inline_ptr, len > 0 ? static_cast<size_t>(len) : 0) {}
#endif
    void mcj_trace(McjGcVisitor& v) override;
};

#if MCJ_GC_MODE != 0
static_assert(sizeof(McjByteArray) == 56 && sizeof(McjIntArray) == 56 &&
              sizeof(McjLongArray) == 56 && sizeof(McjDoubleArray) == 56 &&
              sizeof(McjObjArray) == 56,
              "STW array headers must fit cleanly in 56 bytes (inline tail stays 64-byte aligned)");
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(McjByteArray, elems) == sizeof(McjArrayBase) &&
              offsetof(McjObjArray, elems) == sizeof(McjArrayBase),
              "elems must immediately follow McjArrayBase");
#pragma GCC diagnostic pop
#endif

// Array creation & checked element access
McjObj* mcj_new_prim_array(uint8_t atype, int32_t len);
McjObjArray* mcj_new_obj_array(const McjClassInfo* comp, int32_t len);
McjObj* mcj_multianewarray(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims);
int32_t mcj_array_length(McjObj* arr);
McjObj* mcj_array_clone(McjObj* arr);

int32_t mcj_iaload(McjObj* arr, int32_t idx);
int64_t mcj_laload(McjObj* arr, int32_t idx);
float mcj_faload(McjObj* arr, int32_t idx);
double mcj_daload(McjObj* arr, int32_t idx);
McjObj* mcj_aaload(McjObj* arr, int32_t idx);
int32_t mcj_baload(McjObj* arr, int32_t idx);
int32_t mcj_caload(McjObj* arr, int32_t idx);
int32_t mcj_saload(McjObj* arr, int32_t idx);

void mcj_iastore(McjObj* arr, int32_t idx, int32_t val);
void mcj_lastore(McjObj* arr, int32_t idx, int64_t val);
void mcj_fastore(McjObj* arr, int32_t idx, float val);
void mcj_dastore(McjObj* arr, int32_t idx, double val);
void mcj_aastore(McjObj* arr, int32_t idx, McjObj* val);
void mcj_bastore(McjObj* arr, int32_t idx, int32_t val);
void mcj_castore(McjObj* arr, int32_t idx, int32_t val);
void mcj_sastore(McjObj* arr, int32_t idx, int32_t val);

// Throwable base (inheritable by user exception classes!)
struct McjThrowable : McjObj {
    McjString* detail_message = nullptr;
    McjObj* cause = nullptr; // self means "uninitialized" in Java; nullptr means explicitly no cause
    bool cause_initialized = false;
    std::vector<McjObj*> suppressed;
    std::vector<McjStackTraceEntry> stack_trace;

    explicit McjThrowable(const McjClassInfo* k = &MCJ_CLS_java_lang_Throwable,
                          McjString* msg = nullptr, McjObj* c = nullptr);

    void capture_stack_trace();
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override;
};

// Enum base (inheritable by user enum classes!)
struct McjEnumBase : McjObj {
    McjString* enum_name = nullptr;
    int32_t enum_ordinal = 0;

    explicit McjEnumBase(const McjClassInfo* k) : McjObj(k) {}

    McjString* j_toString() override;
    bool j_equals(McjObj* other) override {
        if (klass && klass->hooks && klass->hooks->j_equals) return klass->hooks->j_equals(this, other) != 0;
        return this == other;
    }
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
    void mcj_trace(McjGcVisitor& v) override;
};

// java.lang.Class
struct McjClass : McjObj {
    const McjClassInfo* target;
    explicit McjClass(const McjClassInfo* t)
        : McjObj(&MCJ_CLS_java_lang_Class), target(t) {}
    McjString* j_toString() override;
};

// Boxed primitive wrappers (inherit from McjNumber where applicable)
struct McjBoxBool : McjObj {
    int32_t value;
    explicit McjBoxBool(int32_t v) : McjObj(&MCJ_CLS_java_lang_Boolean), value(v ? 1 : 0) {}
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxChar : McjObj {
    uint16_t value;
    explicit McjBoxChar(uint16_t v) : McjObj(&MCJ_CLS_java_lang_Character), value(v) {}
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjNumber : McjObj {
    explicit McjNumber(const McjClassInfo* k = &MCJ_CLS_java_lang_Number) : McjObj(k) {}
    virtual int32_t num_int_value() const {
        if (klass && klass->hooks && klass->hooks->num_int_value)
            return klass->hooks->num_int_value(const_cast<McjNumber*>(this));
        mcj_throw_abstract_method("java/lang/Number.intValue()I");
    }
    virtual int64_t num_long_value() const {
        if (klass && klass->hooks && klass->hooks->num_long_value)
            return klass->hooks->num_long_value(const_cast<McjNumber*>(this));
        mcj_throw_abstract_method("java/lang/Number.longValue()J");
    }
    virtual float num_float_value() const {
        if (klass && klass->hooks && klass->hooks->num_float_value)
            return klass->hooks->num_float_value(const_cast<McjNumber*>(this));
        mcj_throw_abstract_method("java/lang/Number.floatValue()F");
    }
    virtual double num_double_value() const {
        if (klass && klass->hooks && klass->hooks->num_double_value)
            return klass->hooks->num_double_value(const_cast<McjNumber*>(this));
        mcj_throw_abstract_method("java/lang/Number.doubleValue()D");
    }
};

struct McjBoxByte : McjNumber {
    int8_t value;
    explicit McjBoxByte(int8_t v) : McjNumber(&MCJ_CLS_java_lang_Byte), value(v) {}
    int32_t num_int_value() const override { return value; }
    int64_t num_long_value() const override { return value; }
    float num_float_value() const override { return static_cast<float>(value); }
    double num_double_value() const override { return static_cast<double>(value); }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxShort : McjNumber {
    int16_t value;
    explicit McjBoxShort(int16_t v) : McjNumber(&MCJ_CLS_java_lang_Short), value(v) {}
    int32_t num_int_value() const override { return value; }
    int64_t num_long_value() const override { return value; }
    float num_float_value() const override { return static_cast<float>(value); }
    double num_double_value() const override { return static_cast<double>(value); }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxInt : McjNumber {
    int32_t value;
    explicit McjBoxInt(int32_t v) : McjNumber(&MCJ_CLS_java_lang_Integer), value(v) {}
    int32_t num_int_value() const override { return value; }
    int64_t num_long_value() const override { return value; }
    float num_float_value() const override { return static_cast<float>(value); }
    double num_double_value() const override { return static_cast<double>(value); }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxLong : McjNumber {
    int64_t value;
    explicit McjBoxLong(int64_t v) : McjNumber(&MCJ_CLS_java_lang_Long), value(v) {}
    int32_t num_int_value() const override { return static_cast<int32_t>(value); }
    int64_t num_long_value() const override { return value; }
    float num_float_value() const override { return static_cast<float>(value); }
    double num_double_value() const override { return static_cast<double>(value); }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxFloat : McjNumber {
    float value;
    explicit McjBoxFloat(float v) : McjNumber(&MCJ_CLS_java_lang_Float), value(v) {}
    int32_t num_int_value() const override { return mcj_f2i(value); }
    int64_t num_long_value() const override { return mcj_f2l(value); }
    float num_float_value() const override { return value; }
    double num_double_value() const override { return static_cast<double>(value); }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

struct McjBoxDouble : McjNumber {
    double value;
    explicit McjBoxDouble(double v) : McjNumber(&MCJ_CLS_java_lang_Double), value(v) {}
    int32_t num_int_value() const override { return mcj_d2i(value); }
    int64_t num_long_value() const override { return mcj_d2l(value); }
    float num_float_value() const override { return static_cast<float>(value); }
    double num_double_value() const override { return value; }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    int32_t j_compareTo(McjObj* other) override;
};

#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjBoxBool> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxChar> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxByte> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxShort> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxInt> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxLong> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxFloat> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBoxDouble> : std::true_type {};
#endif

// Inheritable I/O & Thread base classes (user classes can extend Thread / InputStream / OutputStream / Reader / Writer!)
struct McjInputStream : McjObj {
    explicit McjInputStream(const McjClassInfo* k = &MCJ_CLS_java_io_InputStream) : McjObj(k) {}
    virtual int32_t is_read();
    virtual int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len);
    virtual int64_t is_skip(int64_t n);
    virtual int32_t is_available();
    virtual void is_close();
    virtual void is_mark(int32_t readlimit);
    virtual void is_reset();
    virtual bool is_mark_supported();
    void j_close() override {
        if (klass && klass->hooks && klass->hooks->j_close) { klass->hooks->j_close(this); return; }
        is_close();
    }
};

struct McjOutputStream : McjObj {
    explicit McjOutputStream(const McjClassInfo* k = &MCJ_CLS_java_io_OutputStream) : McjObj(k) {}
    virtual void os_write(int32_t b);
    virtual void os_write_buf(McjByteArray* b, int32_t off, int32_t len);
    virtual void os_flush();
    virtual void os_close();
    void j_close() override {
        if (klass && klass->hooks && klass->hooks->j_close) { klass->hooks->j_close(this); return; }
        os_close();
    }
};

struct McjReader : McjObj {
    explicit McjReader(const McjClassInfo* k = &MCJ_CLS_java_io_Reader) : McjObj(k) {}
    virtual int32_t rdr_read();
    virtual int32_t rdr_read_buf(McjCharArray* cbuf, int32_t off, int32_t len);
    virtual bool rdr_ready();
    virtual void rdr_close();
    void j_close() override {
        if (klass && klass->hooks && klass->hooks->j_close) { klass->hooks->j_close(this); return; }
        rdr_close();
    }
};

struct McjWriter : McjObj {
    explicit McjWriter(const McjClassInfo* k = &MCJ_CLS_java_io_Writer) : McjObj(k) {}
    virtual void wr_write_char(int32_t c);
    virtual void wr_write_buf(McjCharArray* cbuf, int32_t off, int32_t len);
    virtual void wr_write_str(McjString* s, int32_t off, int32_t len);
    virtual void wr_flush();
    virtual void wr_close();
    void j_close() override {
        if (klass && klass->hooks && klass->hooks->j_close) { klass->hooks->j_close(this); return; }
        wr_close();
    }
};

struct McjByteArrayIS : McjInputStream {
    McjByteArray* buf = nullptr;
    int32_t pos = 0;
    int32_t mark_pos = 0;
    int32_t count = 0;
    explicit McjByteArrayIS(const McjClassInfo* k = &MCJ_CLS_java_io_ByteArrayInputStream)
        : McjInputStream(k) {}
    int32_t bais_read();
    int32_t bais_read_buf(McjByteArray* b, int32_t off, int32_t len);
    int64_t bais_skip(int64_t n);
    int32_t bais_available() const;
    void bais_mark(int32_t readlimit);
    void bais_reset();
    int32_t is_read() override;
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override;
    int64_t is_skip(int64_t n) override;
    int32_t is_available() override;
    void is_mark(int32_t readlimit) override;
    void is_reset() override;
    bool is_mark_supported() override;
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjByteArrayOS : McjOutputStream {
    McjByteArray* buf = nullptr;
    int32_t count = 0;
    explicit McjByteArrayOS(const McjClassInfo* k = &MCJ_CLS_java_io_ByteArrayOutputStream)
        : McjOutputStream(k) {}
    void baos_ensure_capacity(int32_t min_cap);
    void baos_write(int32_t b);
    void baos_write_buf(McjByteArray* b, int32_t off, int32_t len);
    void os_write(int32_t b) override;
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override;
    McjString* baos_to_string() const;
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override;
};
#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjByteArrayIS> : std::true_type {};
template <> struct McjGcTrivialPayload<McjByteArrayOS> : std::true_type {};
#endif

struct McjFilterInputStream : McjInputStream {
    McjInputStream* in = nullptr;
    explicit McjFilterInputStream(const McjClassInfo* k = &MCJ_CLS_java_io_FilterInputStream,
                                  McjInputStream* inner = nullptr)
        : McjInputStream(k), in(inner) {}
    int32_t is_read() override;
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override;
    int64_t is_skip(int64_t n) override;
    int32_t is_available() override;
    void is_close() override;
    void is_mark(int32_t readlimit) override;
    void is_reset() override;
    bool is_mark_supported() override;
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjFilterOutputStream : McjOutputStream {
    McjOutputStream* out = nullptr;
    explicit McjFilterOutputStream(const McjClassInfo* k = &MCJ_CLS_java_io_FilterOutputStream,
                                   McjOutputStream* inner = nullptr)
        : McjOutputStream(k), out(inner) {}
    void os_write(int32_t b) override;
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override;
    void os_flush() override;
    void os_close() override;
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjDataOutputStream : McjFilterOutputStream {
    int32_t written = 0;
    explicit McjDataOutputStream(const McjClassInfo* k = &MCJ_CLS_java_io_DataOutputStream,
                                 McjOutputStream* inner = nullptr)
        : McjFilterOutputStream(k, inner) {}
    void os_write(int32_t b) override;
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override;
};

struct McjPrintStream : McjFilterOutputStream {
    bool auto_flush = false;
    bool has_error = false;
    int std_fd = 0; // 1 = stdout, 2 = stderr, 0 = wrap out
    explicit McjPrintStream(const McjClassInfo* k = &MCJ_CLS_java_io_PrintStream,
                            McjOutputStream* inner = nullptr, bool af = false, int fd = 0)
        : McjFilterOutputStream(k, inner), auto_flush(af), std_fd(fd) {}
    void os_write(int32_t b) override;
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override;
    void os_flush() override;
    void os_close() override;
    void ps_print_utf8(std::string_view sv);
    void ps_println_utf8(std::string_view sv);
};

// Inheritable Thread (pimpl state keeps <thread>/<mutex> out of mcj_rt.h)
struct McjThreadImpl;
struct McjThread : McjObj {
    McjThreadImpl* impl = nullptr;
    explicit McjThread(const McjClassInfo* k = &MCJ_CLS_java_lang_Thread);
    ~McjThread() override;
    void j_run() override;
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override;
};

// Inheritable Random (exact Java 48-bit LCG)
struct McjRandom : McjObj {
    std::atomic<int64_t> seed{0};
    double next_next_gaussian = 0.0;
    bool have_next_next_gaussian = false;
    explicit McjRandom(const McjClassInfo* k = &MCJ_CLS_java_util_Random);
    void rnd_set_seed(int64_t s);
    virtual int32_t rnd_next(int32_t bits);
};

// 4-slot SBO + power-of-2 circular buffer for McjListBase (O(1) push/pop at both ends,
// zero malloc/free/dtor_bits: len <= 4 stays inline, larger buffers use a GC-leaf McjByteArray
// matching McjMapImpl::flat_table). Must only be embedded at McjListBase::items (offset sizeof(McjObj)).
struct McjListVec {
    static constexpr uint32_t kInlineCap = 4u;
    using value_type = McjObj*;
    using size_type = size_t;
    using iterator = McjObj**;
    using const_iterator = McjObj* const*;

    McjObj** buf_ = nullptr;
    uint32_t cap_ = 0;   // 0 when inline, else power of 2 >= 8
    uint32_t head_ = 0;  // index of logical element 0 in buf_
    uint32_t len_ = 0;
#if MCJ_GC_MODE != 0
    McjByteArray* backing_ = nullptr; // GC-leaf backing for buf_ (inline slab tail for cap <= 1016, large mmap for > 8192)
#endif
    McjObj* inline_[kInlineCap] = {nullptr, nullptr, nullptr, nullptr};

    McjListVec() noexcept = default;
    McjListVec(const McjListVec& o) {
        assign_slice(o, 0u, o.len_);
    }
    McjListVec(McjListVec&& o) noexcept
        : buf_(o.buf_), cap_(o.cap_), head_(o.head_), len_(o.len_)
#if MCJ_GC_MODE != 0
          , backing_(o.backing_)
#endif
    {
        for (uint32_t i = 0; i < kInlineCap; ++i) {
            inline_[i] = o.inline_[i];
            o.inline_[i] = nullptr;
        }
        o.buf_ = nullptr;
#if MCJ_GC_MODE != 0
        o.backing_ = nullptr;
#endif
        o.cap_ = 0;
        o.head_ = 0;
        o.len_ = 0;
    }
    McjListVec& operator=(const McjListVec& o) {
        if (this != &o) assign_slice(o, 0u, o.len_);
        return *this;
    }
    McjListVec& operator=(const std::vector<McjObj*>& v) {
        assign(v.begin(), v.end());
        return *this;
    }
    operator std::vector<McjObj*>() const {
        std::vector<McjObj*> out;
        out.reserve(len_);
        for (uint32_t i = 0; i < len_; ++i) out.push_back((*this)[i]);
        return out;
    }
    ~McjListVec() noexcept = default;

    bool has_heap() const noexcept { return buf_ != nullptr; }
    size_t size() const noexcept { return static_cast<size_t>(len_); }
    bool empty() const noexcept { return len_ == 0u; }
    size_t capacity() const noexcept { return buf_ ? static_cast<size_t>(cap_) : static_cast<size_t>(kInlineCap); }
    McjObj** raw_data() noexcept { return buf_ ? buf_ : inline_; }
    McjObj* const* raw_data() const noexcept { return buf_ ? buf_ : inline_; }

    McjObj*& operator[](size_t i) noexcept {
        return buf_ ? buf_[(head_ + static_cast<uint32_t>(i)) & (cap_ - 1u)] : inline_[i];
    }
    McjObj* const& operator[](size_t i) const noexcept {
        return buf_ ? buf_[(head_ + static_cast<uint32_t>(i)) & (cap_ - 1u)] : inline_[i];
    }
    McjObj*& front() noexcept { return buf_ ? buf_[head_] : inline_[0]; }
    McjObj* const& front() const noexcept { return buf_ ? buf_[head_] : inline_[0]; }
    McjObj*& back() noexcept {
        return buf_ ? buf_[(head_ + len_ - 1u) & (cap_ - 1u)] : inline_[len_ - 1u];
    }
    McjObj* const& back() const noexcept {
        return buf_ ? buf_[(head_ + len_ - 1u) & (cap_ - 1u)] : inline_[len_ - 1u];
    }

    void linearize_slow() noexcept {
        McjGcDeferGuard _gd;
        uint32_t h = head_;
        uint32_t n = len_;
        uint32_t c = cap_;
        if (n == 0u) {
            head_ = 0u;
            return;
        }
        if (h + n <= c) {
            std::memmove(buf_, buf_ + h, static_cast<size_t>(n) * sizeof(McjObj*));
            uint32_t z = (h > n) ? h : n;
            std::memset(buf_ + z, 0, static_cast<size_t>(h + n - z) * sizeof(McjObj*));
            head_ = 0u;
            return;
        }
        // Wrapped (h + n > c). When n <= c / 2, first = c - h < n <= h, so [0, n) is
        // disjoint from [h, c) and we can compact in O(n) without touching unused slots.
        uint32_t first = c - h;
        uint32_t second = n - first;
        if (n <= h) {
            std::memmove(buf_ + first, buf_, static_cast<size_t>(second) * sizeof(McjObj*));
            std::memcpy(buf_, buf_ + h, static_cast<size_t>(first) * sizeof(McjObj*));
            std::memset(buf_ + h, 0, static_cast<size_t>(first) * sizeof(McjObj*));
            head_ = 0u;
            return;
        }
        auto rev = [](McjObj** p, uint32_t lo, uint32_t hi) noexcept {
            while (lo + 1u < hi) {
                --hi;
                McjObj* t = p[lo];
                p[lo] = p[hi];
                p[hi] = t;
                ++lo;
            }
        };
        rev(buf_, 0u, h);
        rev(buf_, h, c);
        rev(buf_, 0u, c);
        head_ = 0u;
    }

    inline void linearize() noexcept {
        if (buf_ && head_ != 0u) [[unlikely]] linearize_slow();
    }

    McjObj** begin() noexcept { linearize(); return raw_data(); }
    McjObj** end() noexcept { linearize(); return raw_data() + len_; }
    McjObj** data() noexcept { linearize(); return raw_data(); }

    void grow_to(size_t min_cap) {
        if (min_cap <= capacity()) return;
        size_t nc = 8u;
        while (nc < min_cap) {
            if (nc > (size_t(1) << 30)) mcj_throw_oom("list size overflow");
            nc <<= 1;
        }
        size_t bytes = nc * sizeof(McjObj*);
#if MCJ_GC_MODE == 0
        auto* nb = static_cast<McjObj**>(mcj_tlab_alloc(bytes, 16u));
        std::memset(nb, 0, bytes);
#else
        if (bytes > static_cast<size_t>(INT32_MAX)) mcj_throw_oom("list size overflow");
        // Pin the enclosing McjListBase and current backing_ across mcj_alloc.
        // Callers passing a newly allocated element or external source must pin those too.
        McjGcKeep _ko(reinterpret_cast<const uint8_t*>(this) - sizeof(McjObj));
        McjGcKeep _kold(backing_);
        auto* nba = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(bytes));
        auto* nb = reinterpret_cast<McjObj**>(nba->elems.data());
#endif
        McjGcDeferGuard _gd;
        McjObj** old = buf_;
        uint32_t old_cap = cap_;
        uint32_t h = head_;
        uint32_t n = len_;
        if (n > 0u) {
            if (old) {
                uint32_t mask = old_cap - 1u;
                for (uint32_t i = 0; i < n; ++i) nb[i] = old[(h + i) & mask];
            } else {
                for (uint32_t i = 0; i < n; ++i) nb[i] = inline_[i];
            }
        }
        buf_ = nb;
#if MCJ_GC_MODE != 0
        backing_ = nba;
#endif
        cap_ = static_cast<uint32_t>(nc);
        head_ = 0u;
        if (!old) {
            for (uint32_t i = 0; i < kInlineCap; ++i) inline_[i] = nullptr;
        }
    }

    void reserve(size_t n) {
        if (n > capacity()) grow_to(n);
    }

    void shrink_to_fit() noexcept {
#if MCJ_GC_MODE != 0
        if (!buf_) return;
        if (len_ <= kInlineCap) {
            McjObj** old = buf_;
            uint32_t mask = cap_ - 1u;
            uint32_t h = head_;
            McjGcDeferGuard _gd;
            for (uint32_t i = 0; i < len_; ++i) inline_[i] = old[(h + i) & mask];
            for (uint32_t i = len_; i < kInlineCap; ++i) inline_[i] = nullptr;
            buf_ = nullptr;
            backing_ = nullptr;
            cap_ = 0u;
            head_ = 0u;
        }
#endif
    }

    void clear() noexcept {
        McjGcDeferGuard _gd;
        if (buf_) {
            uint32_t mask = cap_ - 1u;
            for (uint32_t i = 0; i < len_; ++i) buf_[(head_ + i) & mask] = nullptr;
        } else {
            for (uint32_t i = 0; i < len_; ++i) inline_[i] = nullptr;
        }
        head_ = 0u;
        len_ = 0u;
    }

    void push_back(McjObj* e) {
        if (!buf_) {
            if (len_ < kInlineCap) [[likely]] {
                inline_[len_++] = e;
                return;
            }
            McjGcKeep _ke(e);
            grow_to(8u);
        } else if (len_ == cap_) [[unlikely]] {
            McjGcKeep _ke(e);
            grow_to(static_cast<size_t>(cap_) * 2u);
        }
        buf_[(head_ + len_) & (cap_ - 1u)] = e;
        ++len_;
    }

    void push_front(McjObj* e) {
        if (!buf_) {
            if (len_ < kInlineCap) {
                McjGcDeferGuard _gd;
                for (uint32_t i = len_; i > 0u; --i) inline_[i] = inline_[i - 1u];
                inline_[0] = e;
                ++len_;
                return;
            }
            McjGcKeep _ke(e);
            grow_to(8u);
        } else if (len_ == cap_) [[unlikely]] {
            McjGcKeep _ke(e);
            grow_to(static_cast<size_t>(cap_) * 2u);
        }
        McjGcDeferGuard _gd;
        head_ = (head_ - 1u) & (cap_ - 1u);
        buf_[head_] = e;
        ++len_;
    }

    void pop_front() noexcept {
        if (len_ == 0u) return;
        McjGcDeferGuard _gd;
        if (!buf_) {
            for (uint32_t i = 1u; i < len_; ++i) inline_[i - 1u] = inline_[i];
            inline_[--len_] = nullptr;
            return;
        }
        buf_[head_] = nullptr;
        head_ = (head_ + 1u) & (cap_ - 1u);
        --len_;
        if (len_ == 0u) head_ = 0u;
    }

    void pop_back() noexcept {
        if (len_ == 0u) return;
        McjGcDeferGuard _gd;
        --len_;
        if (!buf_) {
            inline_[len_] = nullptr;
            return;
        }
        buf_[(head_ + len_) & (cap_ - 1u)] = nullptr;
        if (len_ == 0u) head_ = 0u;
    }

    void insert_at(size_t idx, McjObj* e) {
        if (idx == len_) { push_back(e); return; }
        if (idx == 0u) { push_front(e); return; }
        if (static_cast<size_t>(len_) + 1u > capacity()) {
            McjGcKeep _ke(e);
            grow_to(static_cast<size_t>(len_) + 1u);
        }
        linearize();
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        std::memmove(d + idx + 1u, d + idx, (len_ - idx) * sizeof(McjObj*));
        d[idx] = e;
        ++len_;
    }

    void insert(McjObj** pos, McjObj* e) {
        insert_at(static_cast<size_t>(pos - raw_data()), e);
    }

    template <typename InIt>
    void insert(McjObj** pos, InIt first, InIt last) {
        size_t idx = static_cast<size_t>(pos - raw_data());
        size_t count = static_cast<size_t>(last - first);
        if (count == 0u) return;
        if (static_cast<size_t>(len_) + count > capacity()) grow_to(static_cast<size_t>(len_) + count);
        linearize();
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        if (idx < len_) {
            std::memmove(d + idx + count, d + idx, (len_ - idx) * sizeof(McjObj*));
        }
        for (size_t i = 0; i < count; ++i) d[idx + i] = first[static_cast<ptrdiff_t>(i)];
        len_ += static_cast<uint32_t>(count);
    }

    void erase_at(size_t idx) noexcept {
        if (idx == 0u) { pop_front(); return; }
        if (idx + 1u == len_) { pop_back(); return; }
        linearize();
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        std::memmove(d + idx, d + idx + 1u, (len_ - idx - 1u) * sizeof(McjObj*));
        d[--len_] = nullptr;
    }

    void erase(McjObj** pos) noexcept {
        erase_at(static_cast<size_t>(pos - raw_data()));
    }

    void erase(McjObj** first, McjObj** last) noexcept {
        size_t from = static_cast<size_t>(first - raw_data());
        size_t to = static_cast<size_t>(last - raw_data());
        if (to <= from) return;
        linearize();
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        size_t cnt = to - from;
        if (to < len_) {
            std::memmove(d + from, d + to, (len_ - to) * sizeof(McjObj*));
        }
        for (size_t i = len_ - cnt; i < len_; ++i) d[i] = nullptr;
        len_ -= static_cast<uint32_t>(cnt);
    }

    // Precondition: &src != this; callers should pin src's enclosing McjListBase (pinned here too).
    void assign_slice(const McjListVec& src, size_t off, size_t n) {
        clear();
        if (n == 0u) return;
        McjGcKeep _ks(reinterpret_cast<const uint8_t*>(&src) - sizeof(McjObj));
#if MCJ_GC_MODE != 0
        McjGcKeep _ksb(src.backing_);
#endif
        reserve(n);
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        for (size_t i = 0; i < n; ++i) d[i] = src[off + i];
        head_ = 0u;
        len_ = static_cast<uint32_t>(n);
    }

    void assign(size_t n, McjObj* val) {
        clear();
        if (n == 0u) return;
        McjGcKeep _kv(val);
        reserve(n);
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        for (size_t i = 0; i < n; ++i) d[i] = val;
        head_ = 0u;
        len_ = static_cast<uint32_t>(n);
    }

    template <typename InIt>
    void assign(InIt first, InIt last) {
        clear();
        size_t n = 0;
        for (InIt it = first; it != last; ++it) ++n;
        if (n == 0u) return;
        reserve(n);
        McjGcDeferGuard _gd;
        McjObj** d = raw_data();
        size_t i = 0;
        for (InIt it = first; it != last; ++it, ++i) d[i] = *it;
        head_ = 0u;
        len_ = static_cast<uint32_t>(n);
    }
};

// Inheritable Collections base structs (pimpl-free or lightweight)
struct McjListBase;
struct McjListSubView {
    McjListBase* root;
    McjListBase* parent;
    int32_t offset;
    int32_t size;
    uint32_t expected_mod;
};

struct McjListBase : McjObj {
    // Live subList / unmodifiableList view overlays `items` when `is_subview` is true
    // (keeping sizeof(McjListBase) <= 96 B while preserving McjListVec::kInlineCap == 4).
    union {
        McjListVec items;
        McjListSubView sub;
    };
    uint32_t mod_count = 0;
    bool unmodifiable = false;
    bool synchronized_ops = false;
    bool is_subview = false;
    explicit McjListBase(const McjClassInfo* k = &MCJ_CLS_java_util_ArrayList) noexcept : McjObj(k), items() {}
    McjListBase(const McjListBase& o)
        : McjObj(o), mod_count(o.mod_count), unmodifiable(o.unmodifiable),
          synchronized_ops(o.synchronized_ops), is_subview(o.is_subview) {
        if (is_subview) sub = o.sub;
        else ::new (&items) McjListVec(o.items);
    }
    void init_subview(McjListBase* root, McjListBase* parent, int32_t offset, int32_t size, uint32_t expected_mod) noexcept {
#if MCJ_GC_MODE != 0
        McjGcDeferGuard _gd;
#endif
        sub = McjListSubView{root, parent, offset, size, expected_mod};
        is_subview = true;
    }
    bool gc_needs_dtor() const noexcept { return false; }
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    McjObj* j_iterator() override;
    McjObj* j_clone() override;
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjMapImpl;
struct McjMapBase : McjObj {
#if defined(__linux__) || defined(__ANDROID__)
    static constexpr size_t kInlineImplSize = 80u;
#else
    static constexpr size_t kInlineImplSize = 120u;
#endif
    McjMapImpl* impl = nullptr;
    alignas(8) unsigned char impl_storage[kInlineImplSize];
    explicit McjMapBase(const McjClassInfo* k = &MCJ_CLS_java_util_HashMap);
    ~McjMapBase() override;
    bool gc_needs_dtor() const noexcept;
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    McjObj* j_clone() override;
    virtual bool j_removeEldestEntry(McjObj* eldest) {
        if (klass && klass->hooks && klass->hooks->j_removeEldestEntry)
            return klass->hooks->j_removeEldestEntry(this, eldest) != 0;
        return false;
    }
    void mcj_trace(McjGcVisitor& v) override;
};

#if MCJ_GC_MODE != 0
template <> struct McjGcDynamicDtor<McjString> : std::true_type {};
template <> struct McjGcTrivialPayload<McjStringBuilder> : std::true_type {};
template <> struct McjGcTrivialPayload<McjStringBuffer> : std::true_type {};
template <> struct McjGcTrivialPayload<McjListBase> : std::true_type {};
template <> struct McjGcDynamicDtor<McjMapBase> : std::true_type {};
static_assert(std::is_trivially_destructible_v<McjSbBuf>,
              "McjSbBuf must be trivially destructible for McjGcTrivialPayload<McjStringBuilder>");
static_assert(sizeof(McjStringBuilder) == 56u,
              "McjStringBuilder must stay 56 B");
static_assert(std::is_trivially_destructible_v<McjListVec> &&
              std::is_trivially_destructible_v<McjListSubView>,
              "McjListVec/McjListSubView must be trivially destructible for McjGcTrivialPayload<McjListBase>");
static_assert(sizeof(McjListBase) <= 96u,
              "McjListBase must remain within the 96-byte GC size class");
#if defined(__linux__) || defined(__ANDROID__)
static_assert(sizeof(McjMapBase) <= 112u,
              "McjMapBase must remain within the 112-byte GC size class");
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(McjStringBuilder, buf) == sizeof(McjObj),
              "McjStringBuilder::buf must immediately follow McjObj");
static_assert(offsetof(McjListBase, items) == sizeof(McjObj),
              "McjListBase::items must immediately follow McjObj");
#pragma GCC diagnostic pop
#endif

struct McjSetBase : McjObj {
    McjMapBase* backing = nullptr;
    bool unmodifiable = false;
    bool synchronized_ops = false;
    explicit McjSetBase(const McjClassInfo* k = &MCJ_CLS_java_util_HashSet);
    McjSetBase(const McjClassInfo* k, McjMapBase* existing) : McjObj(k), backing(existing) {}
    McjString* j_toString() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    McjObj* j_iterator() override;
    McjObj* j_clone() override;
    void mcj_trace(McjGcVisitor& v) override;
};
#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjSetBase> : std::true_type {};
#endif

// System.in / System.out / System.err & static singleton getters (extern "C" for LLVM IR)
extern "C" {
McjObj* mcj_sys_in();
McjObj* mcj_sys_out();
McjObj* mcj_sys_err();

// Charset / ByteOrder / RoundingMode / TimeUnit / BigInteger / BigDecimal static field getters
McjObj* mcj_charset_utf8();
McjObj* mcj_charset_iso8859_1();
McjObj* mcj_charset_us_ascii();
McjObj* mcj_charset_utf16();
McjObj* mcj_charset_utf16be();
McjObj* mcj_charset_utf16le();
McjObj* mcj_byte_order_big();
McjObj* mcj_byte_order_little();
McjObj* mcj_bigint_zero();
McjObj* mcj_bigint_one();
McjObj* mcj_bigint_two();
McjObj* mcj_bigint_ten();
McjObj* mcj_bigdec_zero();
McjObj* mcj_bigdec_one();
McjObj* mcj_bigdec_ten();
McjObj* mcj_rounding_mode(int32_t ordinal);
McjObj* mcj_time_unit(int32_t ordinal);
McjObj* mcj_locale_root();
McjObj* mcj_locale_us();
McjObj* mcj_locale_english();
McjObj* mcj_bool_true();
McjObj* mcj_bool_false();
McjObj* mcj_file_separator();
McjObj* mcj_file_path_separator();
McjObj* mcj_collections_empty_list();
McjObj* mcj_collections_empty_set();
McjObj* mcj_collections_empty_map();
McjObj* mcj_string_case_insensitive_order();

// Pure LLVM IR C-ABI shims (defined in mcj_rt_cabi.cpp)
void mcjc_rt_init(int32_t argc, char** argv);
void mcjc_rt_shutdown();
McjObj* mcjc_make_main_args(int32_t argc, char** argv);
void mcjc_print_uncaught_exception(McjObj* ex);
void mcjc_register_class(const McjClassInfo* ci);
void mcjc_register_static_root(McjObj** root_ptr);
void mcjc_register_resources(const McjResourceEntry* entries, size_t count);
void mcjc_register_inherited_annotation(const McjClassInfo* ann_type);
const void* mcjc_mcjobj_ptr_typeinfo();

McjObj* mcjc_new_subobj(const McjClassInfo* ci, int32_t base_kind, size_t total_size);
McjObj* mcjc_new_obj_24(const McjClassInfo* ci);
McjObj* mcjc_new_obj_32(const McjClassInfo* ci);
McjObj* mcjc_new_obj_40(const McjClassInfo* ci);
McjObj* mcjc_new_obj_48(const McjClassInfo* ci);
McjObj* mcjc_new_obj_56(const McjClassInfo* ci);
McjObj* mcjc_new_obj_64(const McjClassInfo* ci);
McjObj* mcjc_new_obj_80(const McjClassInfo* ci);
McjObj* mcjc_new_obj_96(const McjClassInfo* ci);
McjObj* mcjc_new_obj_112(const McjClassInfo* ci);
McjObj* mcjc_new_obj_128(const McjClassInfo* ci);
McjObj* mcjc_clone_subobj(const McjObj* src);

void mcjc_frame_push(McjStackFrame* f, const McjMethodMeta* meta, const int32_t* pc);
void mcjc_frame_pop(McjStackFrame* f);
void mcjc_register_unwind_table(const McjUnwindEntry* entries, size_t count);
void mcjc_stack_check(const void* sp);

void mcjc_clinit_exec(McjClinitState* st, const McjClassInfo* ci, void (*body)());
void mcjc_clinit_exec_slow(McjClinitState* st, const McjClassInfo* ci, void (*body)());
void mcjc_monitorenter(McjObj* obj);
void mcjc_monitorexit(McjObj* obj);

[[noreturn]] void mcjc_throw(McjObj* ex);
[[noreturn]] void mcjc_throw_npe(const char* detail);
[[noreturn]] void mcjc_throw_arith(const char* detail);
[[noreturn]] void mcjc_throw_class_cast(const char* detail);
[[noreturn]] void mcjc_throw_abstract_method(const char* detail);
[[noreturn]] void mcjc_throw_no_such_method(const char* detail);
[[noreturn]] void mcjc_throw_icce(const char* detail);
[[noreturn]] void mcjc_throw_unsatisfied_link(const char* detail);
[[noreturn]] void mcjc_throw_clone_not_supported(const char* detail);
[[noreturn]] void mcjc_throw_aioobe(int32_t idx, int32_t len);
[[noreturn]] void mcjc_throw_negative_array_size(int32_t size);

int32_t mcjc_instanceof(McjObj* obj, const McjClassInfo* ci);
McjObj* mcjc_checkcast(McjObj* obj, const McjClassInfo* ci);
McjObj* mcjc_get_class_obj(const McjClassInfo* ci);
const McjClassInfo* mcjc_array_class(const McjClassInfo* comp);
const McjClassInfo* mcjc_find_class_info(const char* internal_name);
McjObj* mcjc_make_method_type(const char* desc);
McjObj* mcjc_make_method_handle(uint8_t ref_kind, const char* owner, const char* name,
                                const char* desc, McjTrampolineFn fn);

McjObj* mcjc_str_literal(const char* mutf8, size_t len);
McjObj* mcjc_str_concat(McjObj* const* parts, int32_t n);
McjObj* mcjc_val_str_i(int32_t v);
McjObj* mcjc_val_str_j(int64_t v);
McjObj* mcjc_val_str_f(float v);
McjObj* mcjc_val_str_d(double v);
McjObj* mcjc_val_str_z(int32_t v);
McjObj* mcjc_val_str_c(int32_t v);
McjObj* mcjc_val_str_b(int32_t v);
McjObj* mcjc_val_str_s(int32_t v);
McjObj* mcjc_val_str_r(McjObj* o);

McjObj* mcjc_new_prim_array(uint8_t atype, int32_t len);
McjObj* mcjc_new_obj_array(const McjClassInfo* comp, int32_t len);
McjObj* mcjc_multianewarray(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims);
int32_t mcjc_array_length(McjObj* arr);
McjObj* mcjc_array_clone(McjObj* arr);
int32_t mcjc_iaload(McjObj* arr, int32_t idx);
int64_t mcjc_laload(McjObj* arr, int32_t idx);
float mcjc_faload(McjObj* arr, int32_t idx);
double mcjc_daload(McjObj* arr, int32_t idx);
McjObj* mcjc_aaload(McjObj* arr, int32_t idx);
int32_t mcjc_baload(McjObj* arr, int32_t idx);
int32_t mcjc_caload(McjObj* arr, int32_t idx);
int32_t mcjc_saload(McjObj* arr, int32_t idx);
void mcjc_iastore(McjObj* arr, int32_t idx, int32_t val);
void mcjc_lastore(McjObj* arr, int32_t idx, int64_t val);
void mcjc_fastore(McjObj* arr, int32_t idx, float val);
void mcjc_dastore(McjObj* arr, int32_t idx, double val);
void mcjc_aastore(McjObj* arr, int32_t idx, McjObj* val);
void mcjc_bastore(McjObj* arr, int32_t idx, int32_t val);
void mcjc_castore(McjObj* arr, int32_t idx, int32_t val);
void mcjc_sastore(McjObj* arr, int32_t idx, int32_t val);

McjObj* mcjc_box_bool(int32_t v);
McjObj* mcjc_box_byte(int32_t v);
McjObj* mcjc_box_char(int32_t v);
McjObj* mcjc_box_short(int32_t v);
McjObj* mcjc_box_int(int32_t v);
McjObj* mcjc_box_long(int64_t v);
McjObj* mcjc_box_float(float v);
McjObj* mcjc_box_double(double v);
int32_t mcjc_unbox_bool(McjObj* o);
int32_t mcjc_unbox_byte(McjObj* o);
int32_t mcjc_unbox_char(McjObj* o);
int32_t mcjc_unbox_short(McjObj* o);
int32_t mcjc_unbox_int(McjObj* o);
int64_t mcjc_unbox_long(McjObj* o);
float mcjc_unbox_float(McjObj* o);
double mcjc_unbox_double(McjObj* o);
int32_t mcjc_Objects_equals(McjObj* a, McjObj* b);
int32_t mcjc_Objects_hashCode(McjObj* o);
float mcjc_frem(float a, float b);
double mcjc_drem(double a, double b);

McjObj* mcjc_obj_virt_toString(McjObj* o);
int32_t mcjc_obj_virt_equals(McjObj* a, McjObj* b);
int32_t mcjc_obj_virt_hashCode(McjObj* o);
McjObj* mcjc_obj_virt_clone(McjObj* o);
McjObj* mcjc_obj_base_toString(McjObj* o);
int32_t mcjc_obj_base_equals(McjObj* a, McjObj* b);
int32_t mcjc_obj_base_hashCode(McjObj* o);
McjObj* mcjc_obj_base_clone(McjObj* o);

// String.translateEscapes (Java 15+) & lazy IntStream / LongStream / PrimitiveIterator
extern const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator;
extern const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfInt;
extern const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfLong;
McjObj* rt_String_stripIndent(McjObj* self);
McjObj* rt_String_translateEscapes(McjObj* self);
McjObj* rt_IntStream_empty();
McjObj* rt_IntStream_of_1(int32_t v);
McjObj* rt_IntStream_iterate_2(int32_t seed, McjObj* fn);
McjObj* rt_IntStream_iterate_3(int32_t seed, McjObj* has_next, McjObj* fn);
McjObj* rt_IntStream_limit(McjObj* self, int64_t max_size);
McjObj* rt_IntStream_skip(McjObj* self, int64_t n);
McjObj* rt_IntStream_takeWhile(McjObj* self, McjObj* pred);
McjObj* rt_IntStream_dropWhile(McjObj* self, McjObj* pred);
McjObj* rt_IntStream_iterator(McjObj* self);
McjObj* rt_IntStream_findFirst(McjObj* self);
McjObj* rt_IntStream_max(McjObj* self);
McjObj* rt_LongStream_empty();
McjObj* rt_LongStream_of_1(int64_t v);
McjObj* rt_LongStream_of_arr(McjObj* arr);
McjObj* rt_LongStream_iterate_2(int64_t seed, McjObj* fn);
McjObj* rt_LongStream_iterate_3(int64_t seed, McjObj* has_next, McjObj* fn);
McjObj* rt_LongStream_filter(McjObj* self, McjObj* pred);
McjObj* rt_LongStream_map(McjObj* self, McjObj* fn);
McjObj* rt_LongStream_limit(McjObj* self, int64_t max_size);
McjObj* rt_LongStream_skip(McjObj* self, int64_t n);
McjObj* rt_LongStream_takeWhile(McjObj* self, McjObj* pred);
McjObj* rt_LongStream_dropWhile(McjObj* self, McjObj* pred);
McjObj* rt_LongStream_iterator(McjObj* self);
void rt_LongStream_forEach(McjObj* self, McjObj* consumer);
McjObj* rt_LongStream_findFirst(McjObj* self);
int32_t rt_LongStream_anyMatch(McjObj* self, McjObj* pred);
int32_t rt_LongStream_allMatch(McjObj* self, McjObj* pred);
int32_t rt_LongStream_noneMatch(McjObj* self, McjObj* pred);
McjObj* rt_LongStream_min(McjObj* self);
McjObj* rt_LongStream_max(McjObj* self);
int32_t rt_PrimitiveIteratorOfInt_nextInt(McjObj* self);
void rt_PrimitiveIteratorOfInt_forEachRemaining(McjObj* self, McjObj* action);
int64_t rt_PrimitiveIteratorOfLong_nextLong(McjObj* self);
void rt_PrimitiveIteratorOfLong_forEachRemaining(McjObj* self, McjObj* action);
// Format exceptions (cls_ids 641..646) & NavigableMap/NavigableSet range/entry ops
extern const McjClassInfo MCJ_CLS_java_util_IllegalFormatException;
extern const McjClassInfo MCJ_CLS_java_util_MissingFormatArgumentException;
extern const McjClassInfo MCJ_CLS_java_util_UnknownFormatConversionException;
extern const McjClassInfo MCJ_CLS_java_util_IllegalFormatConversionException;
extern const McjClassInfo MCJ_CLS_java_util_MissingFormatWidthException;
extern const McjClassInfo MCJ_CLS_java_util_IllegalFormatArgumentIndexException;
McjObj* mcj_new_IllegalFormatException();
McjObj* mcj_new_MissingFormatArgumentException();
McjObj* mcj_new_UnknownFormatConversionException();
McjObj* mcj_new_IllegalFormatConversionException();
McjObj* mcj_new_MissingFormatWidthException();
McjObj* mcj_new_IllegalFormatArgumentIndexException();
void rt_MissingFormatArgumentException_init_S(McjObj* self, McjObj* s);
void rt_UnknownFormatConversionException_init_S(McjObj* self, McjObj* s);
void rt_IllegalFormatConversionException_init_CCls(McjObj* self, int32_t c, McjObj* cls_obj);
void rt_MissingFormatWidthException_init_S(McjObj* self, McjObj* s);
void rt_IllegalFormatArgumentIndexException_init_I(McjObj* self, int32_t idx);
McjObj* rt_FormatEx_getExtraStr(McjObj* self);
int32_t rt_FormatEx_getExtraInt(McjObj* self);
McjObj* rt_FormatEx_getExtraObj(McjObj* self);
McjObj* rt_Map_ceilingEntry(McjObj* self, McjObj* k);
McjObj* rt_Map_higherEntry(McjObj* self, McjObj* k);
McjObj* rt_Map_lowerEntry(McjObj* self, McjObj* k);
McjObj* rt_Map_descendingKeySet(McjObj* self);
McjObj* rt_Map_subMap_4(McjObj* self, McjObj* from, int32_t from_inc, McjObj* to, int32_t to_inc);
McjObj* rt_Map_headMap_2(McjObj* self, McjObj* to, int32_t to_inc);
McjObj* rt_Map_tailMap_2(McjObj* self, McjObj* from, int32_t from_inc);
McjObj* rt_SortedSet_comparator(McjObj* self);
McjObj* rt_NavSet_subSet_4(McjObj* self, McjObj* from, int32_t from_inc, McjObj* to, int32_t to_inc);
McjObj* rt_NavSet_headSet_2(McjObj* self, McjObj* to, int32_t to_inc);
McjObj* rt_NavSet_tailSet_2(McjObj* self, McjObj* from, int32_t from_inc);
McjObj* rt_NavSet_descendingSet(McjObj* self);
// DoubleStream / PrimitiveIterator$OfDouble / Spliterator$OfDouble (cls_ids 647..649; OptionalDouble is declared above)
extern const McjClassInfo MCJ_CLS_java_util_stream_DoubleStream;
extern const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfDouble;
extern const McjClassInfo MCJ_CLS_java_util_Spliterator_OfDouble;
McjObj* rt_OptionalDouble_empty();
McjObj* rt_OptionalDouble_of(double v);
int32_t rt_OptionalDouble_isPresent(McjObj* self);
int32_t rt_OptionalDouble_isEmpty(McjObj* self);
double rt_OptionalDouble_getAsDouble(McjObj* self);
double rt_OptionalDouble_orElse(McjObj* self, double other);
double rt_OptionalDouble_orElseGet(McjObj* self, McjObj* sup);
double rt_OptionalDouble_orElseThrow(McjObj* self);
double rt_OptionalDouble_orElseThrow_Sup(McjObj* self, McjObj* sup);
void rt_OptionalDouble_ifPresent(McjObj* self, McjObj* action);
void rt_OptionalDouble_ifPresentOrElse(McjObj* self, McjObj* action, McjObj* empty_action);
McjObj* rt_OptionalDouble_stream(McjObj* self);
McjObj* rt_Stream_mapToDouble(McjObj* self, McjObj* fn);
McjObj* rt_IntStream_asDoubleStream(McjObj* self);
McjObj* rt_IntStream_mapToDouble(McjObj* self, McjObj* fn);
McjObj* rt_LongStream_asDoubleStream(McjObj* self);
McjObj* rt_LongStream_mapToDouble(McjObj* self, McjObj* fn);
McjObj* rt_Arrays_stream_D(McjObj* arr);
McjObj* rt_Arrays_stream_D_II(McjObj* arr, int32_t start, int32_t end);
McjObj* rt_DoubleStream_empty();
McjObj* rt_DoubleStream_of_1(double v);
McjObj* rt_DoubleStream_of_arr(McjObj* arr);
McjObj* rt_DoubleStream_iterate_2(double seed, McjObj* fn);
McjObj* rt_DoubleStream_iterate_3(double seed, McjObj* has_next, McjObj* fn);
McjObj* rt_DoubleStream_generate(McjObj* sup);
McjObj* rt_DoubleStream_filter(McjObj* self, McjObj* pred);
McjObj* rt_DoubleStream_map(McjObj* self, McjObj* fn);
McjObj* rt_DoubleStream_peek(McjObj* self, McjObj* consumer);
McjObj* rt_DoubleStream_limit(McjObj* self, int64_t max_size);
McjObj* rt_DoubleStream_skip(McjObj* self, int64_t n);
McjObj* rt_DoubleStream_takeWhile(McjObj* self, McjObj* pred);
McjObj* rt_DoubleStream_dropWhile(McjObj* self, McjObj* pred);
McjObj* rt_DoubleStream_iterator(McjObj* self);
McjObj* rt_DoubleStream_spliterator(McjObj* self);
McjObj* rt_DoubleStream_boxed(McjObj* self);
McjObj* rt_DoubleStream_mapToObj(McjObj* self, McjObj* fn);
McjObj* rt_DoubleStream_mapToInt(McjObj* self, McjObj* fn);
McjObj* rt_DoubleStream_mapToLong(McjObj* self, McjObj* fn);
void rt_DoubleStream_forEach(McjObj* self, McjObj* consumer);
int64_t rt_DoubleStream_count(McjObj* self);
double rt_DoubleStream_sum(McjObj* self);
McjObj* rt_DoubleStream_average(McjObj* self);
McjObj* rt_DoubleStream_min(McjObj* self);
McjObj* rt_DoubleStream_max(McjObj* self);
McjObj* rt_DoubleStream_findFirst(McjObj* self);
int32_t rt_DoubleStream_anyMatch(McjObj* self, McjObj* pred);
int32_t rt_DoubleStream_allMatch(McjObj* self, McjObj* pred);
int32_t rt_DoubleStream_noneMatch(McjObj* self, McjObj* pred);
double rt_DoubleStream_reduce_2(McjObj* self, double identity, McjObj* op);
McjObj* rt_DoubleStream_reduce_1(McjObj* self, McjObj* op);
McjObj* rt_DoubleStream_collect(McjObj* self, McjObj* sup, McjObj* acc_fn, McjObj* comb);
McjObj* rt_DoubleStream_toArray(McjObj* self);
double rt_PrimitiveIteratorOfDouble_nextDouble(McjObj* self);
void rt_PrimitiveIteratorOfDouble_forEachRemaining(McjObj* self, McjObj* action);
McjObj* rt_Spliterators_iterator_D(McjObj* spl);
McjObj* rt_Spliterators_spliterator_D_I(McjObj* arr, int32_t chars);
McjObj* rt_Spliterators_spliterator_D_III(McjObj* arr, int32_t origin, int32_t fence, int32_t chars);
int32_t rt_SpliteratorOfDouble_tryAdvance(McjObj* self, McjObj* action);
void rt_SpliteratorOfDouble_forEachRemaining(McjObj* self, McjObj* action);
McjObj* rt_StreamSupport_doubleStream(McjObj* spl, int32_t parallel);
} // extern "C"

// Fixed byte offset of McjBufferBase::address (5 x int32_t + 4 x bool after McjObj).
inline constexpr size_t kMcjBufferAddressOff = sizeof(McjObj) + 24u;

// Runtime factory & method API declarations
#include "mcj_rt_api.h"

// Native base for java.lang.ref.{Reference,WeakReference,SoftReference,PhantomReference}
// and their Java subclasses (user fields start at align_up_8(sizeof(McjRefObj))).
struct McjRefObj : McjObj {
    enum : uint8_t {
        KIND_WEAK = 0,
        KIND_SOFT = 1,
        KIND_PHANTOM = 2,
    };
    enum : uint8_t {
        STATE_ACTIVE = 0,   // not yet enqueued (or no queue)
        STATE_PENDING = 1,  // cleared during GC STW, awaiting post-STW enqueue
        STATE_ENQUEUED = 2, // currently stored in its ReferenceQueue
        STATE_DEQUEUED = 3, // already removed/polled from ReferenceQueue (cannot re-enqueue)
    };
    std::atomic<McjObj*> referent{nullptr};
    McjObj* queue = nullptr;
    uint8_t kind = KIND_WEAK;
    std::atomic<uint8_t> state{STATE_ACTIVE};

    static uint8_t kind_for_class(const McjClassInfo* k) noexcept {
        for (const McjClassInfo* c = k; c; c = c->super_class) {
            if (c->cls_id == MCJ_CID_SOFT_REFERENCE) return KIND_SOFT;
            if (c->cls_id == MCJ_CID_PHANTOM_REFERENCE) return KIND_PHANTOM;
            if (c->cls_id == MCJ_CID_WEAK_REFERENCE) return KIND_WEAK;
        }
        return KIND_WEAK;
    }

    explicit McjRefObj(const McjClassInfo* ci = &MCJ_CLS_java_lang_ref_Reference)
        : McjObj(ci), kind(kind_for_class(ci)) {}

    void mcj_trace(McjGcVisitor& v) override {
        // Deliberately do NOT trace referent (weak/soft/phantom)!
        v.visit(queue);
    }

    McjObj* j_clone() override {
        mcj_throw_clone_not_supported(klass ? klass->dot_name : "java.lang.ref.Reference");
    }
};
#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjRefObj> : std::true_type {};
#endif
static_assert(std::is_trivially_destructible_v<std::atomic<McjObj*>>);
static_assert(std::is_trivially_destructible_v<std::atomic<uint8_t>>);

// Inheritable AbstractMap$SimpleEntry / SimpleImmutableEntry base.
struct McjMapBase;
struct McjMapEntryObj : McjObj {
    McjObj* key = nullptr;
    McjObj* value = nullptr;
    McjMapBase* owner = nullptr;
    explicit McjMapEntryObj(const McjClassInfo* k = &MCJ_CLS_java_util_AbstractMap_SimpleEntry) noexcept
        : McjObj(k) {}
    McjMapEntryObj(McjObj* k, McjObj* v, McjMapBase* o = nullptr) noexcept
        : McjObj(&MCJ_CLS_java_util_AbstractMap_SimpleEntry), key(k), value(v), owner(o) {}
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override {
        v.visit(key);
        v.visit(value);
        v.visit(owner);
    }
};

// Inheritable ThreadLocal base (id assigned in mcj_rt_concurrent.cpp).
struct McjThreadLocalObj : McjObj {
    uint64_t id = 0;
    McjObj* supplier = nullptr;
    explicit McjThreadLocalObj(const McjClassInfo* k = &MCJ_CLS_java_lang_ThreadLocal);
    void mcj_trace(McjGcVisitor& v) override { v.visit(supplier); }
};

// Inheritable AtomicReference base.
struct McjAtomicRefObj : McjObj {
    std::atomic<McjObj*> val{nullptr};
    explicit McjAtomicRefObj(const McjClassInfo* k = &MCJ_CLS_java_util_concurrent_atomic_AtomicReference) noexcept
        : McjObj(k) {}
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override { v.visit(val.load(std::memory_order_acquire)); }
};

// Inheritable ReentrantLock base (pimpl keeps <mutex>/<condition_variable>/<thread> out of mcj_rt.h;
// intentionally NOT McjGcTrivialPayload so ~McjReentrantLockObj frees impl on sweep).
struct McjReentrantLockImpl;
struct McjReentrantLockObj : McjObj {
    McjReentrantLockImpl* impl = nullptr;
    explicit McjReentrantLockObj(const McjClassInfo* k = &MCJ_CLS_java_util_concurrent_locks_ReentrantLock);
    ~McjReentrantLockObj() override;
};

// Inheritable ExecutorService / ThreadPoolExecutor base (pimpl keeps
// <mutex>/<condition_variable>/<thread>/<deque> out of mcj_rt.h;
// intentionally NOT McjGcTrivialPayload so ~McjExecutorObj cleans up impl on sweep).
struct McjExecutorImpl;
struct McjExecutorObj : McjObj {
    McjExecutorImpl* impl = nullptr;
    explicit McjExecutorObj(const McjClassInfo* k = &MCJ_CLS_java_util_concurrent_ExecutorService);
    McjExecutorObj(const McjClassInfo* k, int32_t max_workers);
    McjExecutorObj(const McjClassInfo* k, McjExecutorImpl* shared_impl) noexcept : McjObj(k), impl(shared_impl) {}
    ~McjExecutorObj() override;
    void mcj_trace(McjGcVisitor& v) override;
};

// Inheritable FutureTask base (pimpl keeps <mutex>/<condition_variable> out of mcj_rt.h;
// intentionally NOT McjGcTrivialPayload so ~McjFutureTaskObj frees impl on sweep).
struct McjFutureTaskImpl;
struct McjFutureTaskObj : McjObj {
    McjFutureTaskImpl* impl = nullptr;
    explicit McjFutureTaskObj(const McjClassInfo* k = &MCJ_CLS_java_util_concurrent_FutureTask);
    ~McjFutureTaskObj() override;
    void j_run() override;
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override;
};

#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjMapEntryObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjThreadLocalObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjAtomicRefObj> : std::true_type {};
#endif
static_assert(alignof(McjMapEntryObj) == 8 && (sizeof(McjMapEntryObj) & 7u) == 0);
static_assert(alignof(McjThreadLocalObj) == 8 && (sizeof(McjThreadLocalObj) & 7u) == 0);
static_assert(alignof(McjAtomicRefObj) == 8 && (sizeof(McjAtomicRefObj) & 7u) == 0);
static_assert(alignof(McjReentrantLockObj) == 8 && (sizeof(McjReentrantLockObj) & 7u) == 0);
static_assert(alignof(McjExecutorObj) == 8 && (sizeof(McjExecutorObj) & 7u) == 0);
static_assert(alignof(McjFutureTaskObj) == 8 && (sizeof(McjFutureTaskObj) & 7u) == 0);

#ifdef MCJ_PLUGIN_HOST
// Subclasses need a real native URLClassLoader prefix, including GC tracing.
struct McjUrlClassLoaderObj : McjObj {
    McjObjArray* urls = nullptr;
    McjObj* parent = nullptr;
    std::atomic<bool> closed{false};
    explicit McjUrlClassLoaderObj(const McjClassInfo* ci = &MCJ_CLS_java_net_URLClassLoader) : McjObj(ci) {}
    void j_close() override { closed = true; }
    void mcj_trace(McjGcVisitor& v) override { v.visit(urls); v.visit(parent); }
};
bool mcj_has_plugin_classes(McjObj* loader);
McjObj* mcj_plugin_defining_loader(const McjClassInfo* ci);
#endif

// Compatibility symbol aliases expected by generated AOT code (aot_dispatch / aot_indy / aot_bytecode)
#define g_rt_cls_Z MCJ_CLS_PRIM_Z
#define g_rt_cls_B MCJ_CLS_PRIM_B
#define g_rt_cls_C MCJ_CLS_PRIM_C
#define g_rt_cls_S MCJ_CLS_PRIM_S
#define g_rt_cls_I MCJ_CLS_PRIM_I
#define g_rt_cls_J MCJ_CLS_PRIM_J
#define g_rt_cls_F MCJ_CLS_PRIM_F
#define g_rt_cls_D MCJ_CLS_PRIM_D
#define g_rt_cls_V MCJ_CLS_PRIM_V

#define g_rt_cls_arr_Z MCJ_CLS_ARR_Z
#define g_rt_cls_arr_B MCJ_CLS_ARR_B
#define g_rt_cls_arr_C MCJ_CLS_ARR_C
#define g_rt_cls_arr_S MCJ_CLS_ARR_S
#define g_rt_cls_arr_I MCJ_CLS_ARR_I
#define g_rt_cls_arr_J MCJ_CLS_ARR_J
#define g_rt_cls_arr_F MCJ_CLS_ARR_F
#define g_rt_cls_arr_D MCJ_CLS_ARR_D

#define g_rt_cls_Object MCJ_CLS_java_lang_Object
#define g_rt_cls_Cloneable MCJ_CLS_java_lang_Cloneable
#define g_rt_cls_Serializable MCJ_CLS_java_io_Serializable
#define g_rt_cls_String MCJ_CLS_java_lang_String
#define g_rt_cls_Enum MCJ_CLS_java_lang_Enum
#define g_rt_cls_Boolean MCJ_CLS_java_lang_Boolean
#define g_rt_cls_Byte MCJ_CLS_java_lang_Byte
#define g_rt_cls_Short MCJ_CLS_java_lang_Short
#define g_rt_cls_Character MCJ_CLS_java_lang_Character
#define g_rt_cls_Integer MCJ_CLS_java_lang_Integer
#define g_rt_cls_Long MCJ_CLS_java_lang_Long
#define g_rt_cls_Float MCJ_CLS_java_lang_Float
#define g_rt_cls_Double MCJ_CLS_java_lang_Double
#define g_rt_cls_Throwable MCJ_CLS_java_lang_Throwable
#define g_rt_cls_Error MCJ_CLS_java_lang_Error
#define g_rt_cls_Exception MCJ_CLS_java_lang_Exception
#define g_rt_cls_RuntimeException MCJ_CLS_java_lang_RuntimeException

inline McjObj* mcj_box_bool(int32_t v) { return rt_Boolean_valueOf_Z(v); }
inline McjObj* mcj_box_byte(int32_t v) { return rt_Byte_valueOf_B(v); }
inline McjObj* mcj_box_char(int32_t v) { return rt_Character_valueOf(v); }
inline McjObj* mcj_box_short(int32_t v) { return rt_Short_valueOf_S(v); }
inline McjObj* mcj_box_int(int32_t v) { return rt_Integer_valueOf_I(v); }
inline McjObj* mcj_box_long(int64_t v) { return rt_Long_valueOf_J(v); }
inline McjObj* mcj_box_float(float v) { return rt_Float_valueOf_F(v); }
inline McjObj* mcj_box_double(double v) { return rt_Double_valueOf_D(v); }

inline int32_t mcj_unbox_bool(McjObj* o) { return rt_Boolean_booleanValue(o); }
inline int32_t mcj_unbox_byte(McjObj* o) { return rt_Number_byteValue(o); }
inline int32_t mcj_unbox_char(McjObj* o) { return rt_Character_charValue(o); }
inline int32_t mcj_unbox_short(McjObj* o) { return rt_Number_shortValue(o); }
inline int32_t mcj_unbox_int(McjObj* o) { return rt_Number_intValue(o); }
inline int64_t mcj_unbox_long(McjObj* o) { return rt_Number_longValue(o); }
inline float mcj_unbox_float(McjObj* o) { return rt_Number_floatValue(o); }
inline double mcj_unbox_double(McjObj* o) { return rt_Number_doubleValue(o); }

inline int32_t mcj_Float_floatToIntBits(float v) { return rt_Float_floatToIntBits(v); }
inline int32_t mcj_Float_compare(float a, float b) { return rt_Float_compare(a, b); }
inline int64_t mcj_Double_doubleToLongBits(double v) { return rt_Double_doubleToLongBits(v); }
inline int32_t mcj_Double_compare(double a, double b) { return rt_Double_compare(a, b); }
inline McjObj* mcj_Enum_name(McjObj* o) { return rt_Enum_name(o); }
inline McjObj* mcj_Object_clone(McjObj* o) { return rt_Object_clone(o); }
inline int32_t mcj_Objects_equals(McjObj* a, McjObj* b) { return rt_Objects_equals(a, b); }
inline int32_t mcj_String_equals(McjObj* a, McjObj* b) { return rt_String_equals(a, b); }

