// last upstream patch: 2025-01-26
// https://github.com/cameron314/concurrentqueue/commit/0d54c6794510018f42b1b987f55c313dd1358320

// Copyright (c) 2013-2020, Cameron Desrochers
// Copyright (c) 2023-2026 Logan McDougall
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE or copy at http://www.boost.org/LICENSE_1_0.txt)

// This queue has been modified from the original at:
// https://github.com/cameron314/concurrentqueue/blob/master/concurrentqueue.h
// for integration within TooManyCooks:
// - Removed explicit producers. Only implicit producers remain.
// - Cleaned up / modernized code and made operations infallible. The only
// remaining failure mode is std::bad_alloc, which we do not attempt to handle.

// The original software is offered under either the BSD or Boost license.
// The Boost license has been chosen here for compatibility.

#pragma once

#include "tmc/detail/compat.hpp"
#include "tmc/detail/impl.hpp" // IWYU pragma: keep

#if defined(__GNUC__) && !defined(__INTEL_COMPILER)
// Disable -Wconversion warnings (spuriously triggered when Traits::size_t and
// Traits::index_t are set to < 32 bits, causing integer promotion, causing
// warnings upon assigning any computed values)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"

#ifdef MCDBGQ_USE_RELACY
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"
#endif
#endif

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4146 4293 4307 4309 4706)
#if (!defined(_HAS_CXX17) || !_HAS_CXX17)
// VS2019 with /W4 warns about constant conditional expressions but unless
// /std=c++17 or higher does not support `if constexpr`, so we have no choice
// but to simply disable the warning
#pragma warning(disable : 4127) // conditional expression is constant
#endif
#endif

#if defined(__APPLE__)
#include "TargetConditionals.h"
#endif

#ifdef MCDBGQ_USE_RELACY
#include "relacy/relacy_std.hpp"
#include "relacy_shims.h"
// We only use malloc/free anyway, and the delete macro messes up `= delete`
// method declarations. We'll override the default trait malloc ourselves
// without a macro.
#undef new
#undef delete
#undef malloc
#undef free
#else
#include <atomic>
#include <cassert>
#endif

#if defined(MCDBGQ_USE_RELACY) || (defined(__APPLE__) && TARGET_OS_IPHONE) ||  \
  defined(__MVS__) || defined(TMC_MOODYCAMEL_NO_THREAD_LOCAL)
#include <thread>
#endif

#include "tmc/detail/tiny_lock.hpp" // used for thread exit synchronization
#include <algorithm>
#include <array>
#include <climits> // for CHAR_BIT
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <type_traits>

// Platform-specific definitions of a numeric thread ID type and an invalid
// value
namespace tmc::queue {
namespace details {
template <typename thread_id_t> struct thread_id_converter {
  typedef thread_id_t thread_id_numeric_size_t;
  typedef thread_id_t thread_id_hash_t;
  static thread_id_hash_t prehash(thread_id_t const& x) { return x; }
};
} // namespace details
} // namespace tmc::queue
#if defined(MCDBGQ_USE_RELACY)
namespace tmc::queue {
namespace details {
typedef std::uint32_t thread_id_t;
static const thread_id_t invalid_thread_id = 0xFFFFFFFFU;
static const thread_id_t invalid_thread_id2 = 0xFFFFFFFEU;
static inline thread_id_t thread_id() { return rl::thread_index(); }
} // namespace details
} // namespace tmc::queue
#elif defined(_WIN32) || defined(__WINDOWS__) || defined(__WIN32__)
// No sense pulling in windows.h in a header, we'll manually declare the
// function we use and rely on backwards-compatibility for this not to break
extern "C" __declspec(dllimport) unsigned long __stdcall
GetCurrentThreadId(void);
namespace tmc::queue {
namespace details {
static_assert(
  sizeof(unsigned long) == sizeof(std::uint32_t),
  "Expected size of unsigned long to be 32 bits on Windows"
);
typedef std::uint32_t thread_id_t;
static const thread_id_t invalid_thread_id =
  0; // See http://blogs.msdn.com/b/oldnewthing/archive/2004/02/23/78395.aspx
static const thread_id_t invalid_thread_id2 =
  0xFFFFFFFFU; // Not technically guaranteed to be invalid, but is never used
               // in practice. Note that all Win32 thread IDs are presently
               // multiples of 4.
static inline thread_id_t thread_id() {
  return static_cast<thread_id_t>(::GetCurrentThreadId());
}
} // namespace details
} // namespace tmc::queue
#elif (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__MVS__) ||          \
  defined(TMC_MOODYCAMEL_NO_THREAD_LOCAL)
namespace tmc::queue {
namespace details {
static_assert(
  sizeof(std::thread::id) == 4 || sizeof(std::thread::id) == 8,
  "std::thread::id is expected to be either 4 or 8 bytes"
);

typedef std::thread::id thread_id_t;
static const thread_id_t invalid_thread_id; // Default ctor creates invalid ID

// Note we don't define a invalid_thread_id2 since std::thread::id doesn't have
// one; it's only used if TMC_MOODYCAMEL_CPP11_THREAD_LOCAL_SUPPORTED is defined
// anyway, which it won't be.
static inline thread_id_t thread_id() { return std::this_thread::get_id(); }

template <std::size_t> struct thread_id_size {};
template <> struct thread_id_size<4> {
  typedef std::uint32_t numeric_t;
};
template <> struct thread_id_size<8> {
  typedef std::uint64_t numeric_t;
};

template <> struct thread_id_converter<thread_id_t> {
  typedef thread_id_size<sizeof(thread_id_t)>::numeric_t
    thread_id_numeric_size_t;
#ifndef __APPLE__
  typedef std::size_t thread_id_hash_t;
#else
  typedef thread_id_numeric_size_t thread_id_hash_t;
#endif

  static thread_id_hash_t prehash(thread_id_t const& x) {
#ifndef __APPLE__
    return std::hash<std::thread::id>()(x);
#else
    return *reinterpret_cast<thread_id_hash_t const*>(&x);
#endif
  }
};
} // namespace details
} // namespace tmc::queue
#else
// Use a nice trick from this answer: http://stackoverflow.com/a/8438730/21475
// In order to get a numeric thread ID in a platform-independent way, we use a
// thread-local static variable's address as a thread identifier :-)
namespace tmc::queue {
namespace details {
typedef std::uintptr_t thread_id_t;
static const thread_id_t invalid_thread_id = 0; // Address can't be nullptr
static const thread_id_t invalid_thread_id2 =
  1; // Member accesses off a null pointer are also generally invalid. Plus
     // it's not aligned.
inline thread_id_t thread_id() {
  static thread_local int x;
  return reinterpret_cast<thread_id_t>(&x);
}
} // namespace details
} // namespace tmc::queue
#endif

// Exceptions
#ifndef TMC_MOODYCAMEL_EXCEPTIONS_ENABLED
#if (defined(_MSC_VER) && defined(_CPPUNWIND)) ||                              \
  (defined(__GNUC__) && defined(__EXCEPTIONS)) ||                              \
  (!defined(_MSC_VER) && !defined(__GNUC__))
#define TMC_MOODYCAMEL_EXCEPTIONS_ENABLED
#endif
#endif
#ifdef TMC_MOODYCAMEL_EXCEPTIONS_ENABLED
#define TMC_MOODYCAMEL_TRY try
#define TMC_MOODYCAMEL_CATCH(...) catch (__VA_ARGS__)
#define TMC_MOODYCAMEL_RETHROW throw
#define TMC_MOODYCAMEL_THROW(expr) throw(expr)
#else
#define TMC_MOODYCAMEL_TRY if constexpr (true)
#define TMC_MOODYCAMEL_CATCH(...) else if constexpr (false)
#define TMC_MOODYCAMEL_RETHROW
#define TMC_MOODYCAMEL_THROW(expr)
#endif

#ifndef TMC_MOODYCAMEL_NOEXCEPT
#if !defined(TMC_MOODYCAMEL_EXCEPTIONS_ENABLED)
#define TMC_MOODYCAMEL_NOEXCEPT
#define TMC_MOODYCAMEL_NOEXCEPT_CTOR(expr) true
#define TMC_MOODYCAMEL_NOEXCEPT_ASSIGN(expr) true
#else
#define TMC_MOODYCAMEL_NOEXCEPT noexcept
#define TMC_MOODYCAMEL_NOEXCEPT_CTOR(expr) noexcept(expr)
#define TMC_MOODYCAMEL_NOEXCEPT_ASSIGN(expr) noexcept(expr)
#endif
#endif

namespace tmc::queue {
namespace details {
#ifndef TMC_MOODYCAMEL_ALIGNAS
// VS2013 doesn't support alignas or alignof, and align() requires a constant
// literal
#if defined(_MSC_VER) && _MSC_VER <= 1800
#define TMC_MOODYCAMEL_ALIGNAS(alignment) __declspec(align(alignment))
#define TMC_MOODYCAMEL_ALIGNOF(obj) __alignof(obj)
#define TMC_MOODYCAMEL_ALIGNED_TYPE_LIKE(T, obj)                               \
  typename details::Vs2013Aligned<std::alignment_of<obj>::value, T>::type
template <int Align, typename T>
struct Vs2013Aligned {}; // default, unsupported alignment
template <typename T> struct Vs2013Aligned<1, T> {
  typedef __declspec(align(1)) T type;
};
template <typename T> struct Vs2013Aligned<2, T> {
  typedef __declspec(align(2)) T type;
};
template <typename T> struct Vs2013Aligned<4, T> {
  typedef __declspec(align(4)) T type;
};
template <typename T> struct Vs2013Aligned<8, T> {
  typedef __declspec(align(8)) T type;
};
template <typename T> struct Vs2013Aligned<16, T> {
  typedef __declspec(align(16)) T type;
};
template <typename T> struct Vs2013Aligned<32, T> {
  typedef __declspec(align(32)) T type;
};
template <typename T> struct Vs2013Aligned<64, T> {
  typedef __declspec(align(64)) T type;
};
template <typename T> struct Vs2013Aligned<128, T> {
  typedef __declspec(align(128)) T type;
};
template <typename T> struct Vs2013Aligned<256, T> {
  typedef __declspec(align(256)) T type;
};
#else
template <typename T> struct identity {
  typedef T type;
};
#define TMC_MOODYCAMEL_ALIGNAS(alignment) alignas(alignment)
#define TMC_MOODYCAMEL_ALIGNOF(obj) alignof(obj)
#define TMC_MOODYCAMEL_ALIGNED_TYPE_LIKE(T, obj)                               \
  alignas(alignof(obj)) typename details::identity<T>::type
#endif
#endif
} // namespace details
} // namespace tmc::queue

// TSAN can false report races in lock-free code.  To enable TSAN to be used
// from projects that use this one, we can apply per-function compile-time
// suppression. See
// https://clang.llvm.org/docs/ThreadSanitizer.html#has-feature-thread-sanitizer
#define TMC_MOODYCAMEL_NO_TSAN
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#undef TMC_MOODYCAMEL_NO_TSAN
#define TMC_MOODYCAMEL_NO_TSAN __attribute__((no_sanitize("thread")))
#define TMC_MOODYCAMEL_HAS_TSAN
#endif // TSAN
#endif // TSAN

#ifdef TMC_MOODYCAMEL_HAS_TSAN
#include "sanitizer/tsan_interface.h"
#endif

#ifdef TMC_MOODYCAMEL_QUEUE_INTERNAL_DEBUG
#include "internal/concurrentqueue_internal_debug.h"
#endif

namespace tmc::queue {

// Default traits for the ConcurrentQueue. To change some of the
// traits without re-implementing all of them, inherit from this
// struct and shadow the declarations you wish to be different;
// since the traits are used as a template type parameter, the
// shadowed declarations will be used where defined, and the defaults
// otherwise.
struct ConcurrentQueueDefaultTraits {
  // General-purpose size type. std::size_t is strongly recommended.
  typedef std::size_t size_t;

  // The type used for the enqueue and dequeue indices. Must be at least as
  // large as size_t. Should be significantly larger than the number of elements
  // you expect to hold at once, especially if you have a high turnover rate;
  // for example, on 32-bit x86, if you expect to have over a hundred million
  // elements or pump several million elements through your queue in a very
  // short space of time, using a 32-bit type *may* trigger a race condition.
  // A 64-bit int type is recommended in that case, and in practice will
  // prevent a race condition no matter the usage of the queue. Note that
  // whether the queue is lock-free with a 64-int type depends on the whether
  // std::atomic<std::size_t> is lock-free, which is platform-specific.
  typedef std::size_t index_t;

  // Internally, all elements are enqueued and dequeued from multi-element
  // blocks; this is the smallest controllable unit. If you expect few elements
  // but many producers, a smaller block size should be favoured. For few
  // producers and/or many elements, a larger block size is preferred. A sane
  // default is provided. Must be a power of 2.
  static const size_t PRODUCER_BLOCK_SIZE = 512;

  // TZCNT: setting this to 2 has a small positive impact on some benchmarks,
  // and negative impact on others.
  // TODO re-test this now that this queue is used for ingest only
  static const size_t ELEM_INTERLEAVING = 1;

  // How many full blocks can be expected for a single implicit producer? This
  // should reflect that number's maximum for optimal performance. Must be a
  // power of 2.
  static const size_t IMPLICIT_INITIAL_INDEX_SIZE = 32;

  // The initial size of the hash table mapping thread IDs to implicit
  // producers. Note that the hash is resized every time it becomes half full.
  // Must be a power of two, and either 0 or at least 1. This must be non-zero.
  static const size_t INITIAL_IMPLICIT_PRODUCER_HASH_SIZE = 32;

  // Whether to recycle dynamically-allocated blocks into an internal free list
  // or not. If false, only pre-allocated blocks (controlled by the constructor
  // arguments) will be recycled, and all others will be `free`d back to the
  // heap.
  static const bool RECYCLE_ALLOCATED_BLOCKS = false;

#ifndef MCDBGQ_USE_RELACY
  static inline std::byte* malloc(size_t size) { return new std::byte[size]; }
  static inline void free(void* ptr) { delete[] static_cast<std::byte*>(ptr); }
#else
  // Debug versions when running under the Relacy race detector (ignore
  // these in user code)
  static inline std::byte* malloc(size_t size) {
    return static_cast<std::byte*>(rl::rl_malloc(size, $));
  }
  static inline void free(void* ptr) { return rl::rl_free(ptr, $); }
#endif
};

template <typename T, typename Traits> class ConcurrentQueue;
class ConcurrentQueueTests;

namespace details {

template <bool use64> struct _hash_32_or_64 {
  static inline std::uint32_t hash(std::uint32_t h) {
    // MurmurHash3 finalizer -- see
    // https://code.google.com/p/smhasher/source/browse/trunk/MurmurHash3.cpp
    // Since the thread ID is already unique, all we really want to do is
    // propagate that uniqueness evenly across all the bits, so that we can use
    // a subset of the bits while reducing collisions significantly
    h ^= h >> 16;
    h *= 0x85ebca6b;
    h ^= h >> 13;
    h *= 0xc2b2ae35;
    return h ^ (h >> 16);
  }
};
template <> struct _hash_32_or_64<1> {
  static inline std::uint64_t hash(std::uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccd;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53;
    return h ^ (h >> 33);
  }
};
template <std::size_t size>
struct hash_32_or_64 : public _hash_32_or_64<(size > 4)> {};

static inline size_t hash_thread_id(thread_id_t id) {
  static_assert(
    sizeof(thread_id_t) <= 8,
    "Expected a platform where thread IDs are at most 64-bit values"
  );
  return static_cast<size_t>(
    hash_32_or_64<sizeof(thread_id_converter<thread_id_t>::thread_id_hash_t)>::
      hash(thread_id_converter<thread_id_t>::prehash(id))
  );
}

// T must be an unsigned integer type
template <typename T> static inline bool circular_less_than(T a, T b) {
  return static_cast<T>(a - b) >
         static_cast<T>(
           static_cast<T>(1) << (static_cast<T>(sizeof(T) * CHAR_BIT - 1))
         );
  // Note: extra parens around rhs of operator<< is MSVC bug:
  // https://developercommunity2.visualstudio.com/t/C4554-triggers-when-both-lhs-and-rhs-is/10034931
  // silencing the bug requires #pragma warning(disable: 4554) around the
  // calling code and has no effect when done here.
}

template <typename U>
static inline std::byte* align_for(std::byte* ptr TMC_LIFETIMEBOUND) {
  const std::size_t alignment = std::alignment_of<U>::value;
  return ptr +
         (alignment - (reinterpret_cast<std::uintptr_t>(ptr) % alignment)) %
           alignment;
}

// T must be an unsigned integer type
template <typename T> static inline T ceil_to_pow_2(T x) {
  // Adapted from
  // http://graphics.stanford.edu/~seander/bithacks.html#RoundUpPowerOf2
  --x;
  x |= x >> 1;
  x |= x >> 2;
  x |= x >> 4;
  for (std::size_t i = 1; i < sizeof(T); i <<= 1) {
    x |= x >> (i << 3);
  }
  ++x;
  return x;
}

template <typename T> static inline T const& nomove(T const& x) { return x; }

template <typename It>
static inline auto deref_noexcept(It& it) TMC_MOODYCAMEL_NOEXCEPT
  -> decltype(*it) {
  return *it;
}

#if defined(__clang__) || !defined(__GNUC__) || __GNUC__ > 4 ||                \
  (__GNUC__ == 4 && __GNUC_MINOR__ >= 8)
template <typename T>
struct is_trivially_destructible : std::is_trivially_destructible<T> {};
#else
template <typename T>
struct is_trivially_destructible : std::has_trivial_destructor<T> {};
#endif

#ifdef MCDBGQ_USE_RELACY
typedef RelacyThreadExitListener ThreadExitListener;
typedef RelacyThreadExitNotifier ThreadExitNotifier;
#else
class ThreadExitNotifier;

struct ThreadExitListener {
  typedef void (*callback_t)(void*);
  callback_t callback;
  void* userData;

  ThreadExitListener* next;  // reserved for use by the ThreadExitNotifier
  ThreadExitNotifier* chain; // reserved for use by the ThreadExitNotifier
};

class ThreadExitNotifier {
public:
  static void subscribe(ThreadExitListener* listener) {
    auto& tlsInst = instance();
    tmc::tiny_lock_guard lg{mutex()};
    listener->next = tlsInst.tail;
    listener->chain = &tlsInst;
    tlsInst.tail = listener;
  }

  static void unsubscribe(ThreadExitListener* listener) {
    tmc::tiny_lock_guard lg{mutex()};
    if (!listener->chain) {
      return; // race with ~ThreadExitNotifier
    }
    auto& tlsInst = *listener->chain;
    listener->chain = nullptr;
    ThreadExitListener** prev = &tlsInst.tail;
    for (auto ptr = tlsInst.tail; ptr != nullptr; ptr = ptr->next) {
      if (ptr == listener) {
        *prev = ptr->next;
        break;
      }
      prev = &ptr->next;
    }
  }

private:
  ThreadExitNotifier() : tail(nullptr) {}
  ThreadExitNotifier(ThreadExitNotifier const&) = delete;
  ThreadExitNotifier& operator=(ThreadExitNotifier const&) = delete;

  ~ThreadExitNotifier() {
    // This thread is about to exit, let everyone know!
    assert(
      this == &instance() &&
      "If this assert fails, you likely have a buggy compiler! Change the "
      "preprocessor "
      "conditions such that TMC_MOODYCAMEL_CPP11_THREAD_LOCAL_SUPPORTED is no "
      "longer defined."
    );
    tmc::tiny_lock_guard lg{mutex()};
    for (auto ptr = tail; ptr != nullptr; ptr = ptr->next) {
      ptr->chain = nullptr;
      ptr->callback(ptr->userData);
    }
  }

#ifdef TMC_WINDOWS_DLL
  // The thread-local instance and the mutex must each exist exactly once in
  // the program. If these were inline, every DLL / executable that uses TMC
  // would get its own copy, and a listener that was subscribed from one module
  // and unsubscribed from another would not be synchronized by the same mutex.
  // Instead they are defined in (and exported from) the translation unit that
  // defines TMC_IMPL.
  static TMC_DECL ThreadExitNotifier& instance();
  static TMC_DECL tmc::tiny_lock& mutex();
#else
  // Thread-local
  static inline ThreadExitNotifier& instance() {
    static thread_local ThreadExitNotifier notifier;
    return notifier;
  }

  static inline tmc::tiny_lock& mutex() {
    // Must be static because the ThreadExitNotifier could be destroyed while
    // unsubscribe is called
    static tmc::tiny_lock mutex;
    return mutex;
  }
#endif

private:
  ThreadExitListener* tail;
};

#if defined(TMC_WINDOWS_DLL) && defined(TMC_IMPL)
// Thread-local
ThreadExitNotifier& ThreadExitNotifier::instance() {
  static thread_local ThreadExitNotifier notifier;
  return notifier;
}

tmc::tiny_lock& ThreadExitNotifier::mutex() {
  // Must be static because the ThreadExitNotifier could be destroyed while
  // unsubscribe is called
  static tmc::tiny_lock mutex;
  return mutex;
}
#endif
#endif

template <typename T> struct static_is_lock_free_num {
  enum { value = 0 };
};
template <> struct static_is_lock_free_num<signed char> {
  enum { value = ATOMIC_CHAR_LOCK_FREE };
};
template <> struct static_is_lock_free_num<short> {
  enum { value = ATOMIC_SHORT_LOCK_FREE };
};
template <> struct static_is_lock_free_num<int> {
  enum { value = ATOMIC_INT_LOCK_FREE };
};
template <> struct static_is_lock_free_num<long> {
  enum { value = ATOMIC_LONG_LOCK_FREE };
};
template <> struct static_is_lock_free_num<long long> {
  enum { value = ATOMIC_LLONG_LOCK_FREE };
};
template <typename T>
struct static_is_lock_free
    : static_is_lock_free_num<typename std::make_signed<T>::type> {};
template <> struct static_is_lock_free<bool> {
  enum { value = ATOMIC_BOOL_LOCK_FREE };
};
template <typename U> struct static_is_lock_free<U*> {
  enum { value = ATOMIC_POINTER_LOCK_FREE };
};
} // namespace details

template <typename T, typename Traits = ConcurrentQueueDefaultTraits>
class ConcurrentQueue {
public:
  // Must be an unsigned integer type
  typedef typename Traits::index_t index_t;
  typedef typename Traits::size_t size_t;

  static constexpr size_t PRODUCER_BLOCK_SIZE =
    static_cast<size_t>(Traits::PRODUCER_BLOCK_SIZE);
  static constexpr size_t BLOCK_MASK =
    static_cast<size_t>(Traits::PRODUCER_BLOCK_SIZE) - 1;

  static constexpr size_t BLOCK_EMPTY_ELEM_SIZE =
    PRODUCER_BLOCK_SIZE < TMC_PLATFORM_BITS ? PRODUCER_BLOCK_SIZE
                                            : TMC_PLATFORM_BITS;
  static constexpr size_t BLOCK_EMPTY_MASK =
    PRODUCER_BLOCK_SIZE < TMC_PLATFORM_BITS
      ? (TMC_ONE_BIT << Traits::PRODUCER_BLOCK_SIZE) - 1
      : TMC_ALL_ONES;
  static constexpr size_t BLOCK_EMPTY_ARRAY_SIZE =
    PRODUCER_BLOCK_SIZE < TMC_PLATFORM_BITS
      ? 1
      : (PRODUCER_BLOCK_SIZE / TMC_PLATFORM_BITS);

  static constexpr size_t ELEM_INTERLEAVING = Traits::ELEM_INTERLEAVING;
  static constexpr size_t ELEM_INTERLEAVING_MASK = ELEM_INTERLEAVING - 1;
  static constexpr size_t ELEMS_PER_CACHELINE = TMC_CACHE_LINE_SIZE / sizeof(T);
  static constexpr size_t ELEM_INTERLEAVING_ALL_MASK =
    (ELEMS_PER_CACHELINE * ELEM_INTERLEAVING) - 1;

  static constexpr size_t IMPLICIT_INITIAL_INDEX_SIZE =
    static_cast<size_t>(Traits::IMPLICIT_INITIAL_INDEX_SIZE);
  static constexpr size_t INITIAL_IMPLICIT_PRODUCER_HASH_SIZE =
    static_cast<size_t>(Traits::INITIAL_IMPLICIT_PRODUCER_HASH_SIZE);

  static_assert(
    sizeof(index_t) >= sizeof(size_t),
    "Traits::index_t must be at least as wide as Traits::size_t"
  );
  static_assert(
    (PRODUCER_BLOCK_SIZE > 1) && !(PRODUCER_BLOCK_SIZE & (BLOCK_MASK)),
    "Traits::PRODUCER_BLOCK_SIZE must be a power of 2 (and at least 2)"
  );
  static_assert(
    (BLOCK_EMPTY_ARRAY_SIZE >= 1) &&
      !(BLOCK_EMPTY_ARRAY_SIZE & (BLOCK_EMPTY_ARRAY_SIZE - 1)),
    "Traits::BLOCK_EMPTY_ARRAY_SIZE must be a power of 2 (and at least 1)"
  );
  static_assert(
    (IMPLICIT_INITIAL_INDEX_SIZE > 1) &&
      !(IMPLICIT_INITIAL_INDEX_SIZE & (IMPLICIT_INITIAL_INDEX_SIZE - 1)),
    "Traits::IMPLICIT_INITIAL_INDEX_SIZE must be a power of 2 (and "
    "greater than 1)"
  );
  static_assert(
    !(INITIAL_IMPLICIT_PRODUCER_HASH_SIZE &
      (INITIAL_IMPLICIT_PRODUCER_HASH_SIZE - 1)),
    "Traits::INITIAL_IMPLICIT_PRODUCER_HASH_SIZE must be a power of 2"
  );
  static_assert(
    INITIAL_IMPLICIT_PRODUCER_HASH_SIZE >= 1,
    "Traits::INITIAL_IMPLICIT_PRODUCER_HASH_SIZE must be at least 1"
  );

public:
  // Creates a queue with `capacity` preallocated blocks. This method is not
  // thread safe -- it is up to the user to ensure that the queue is fully
  // constructed before it starts being used by other threads (this includes
  // making the memory effects of construction visible, possibly with a memory
  // barrier).
  explicit ConcurrentQueue(size_t capacity = 1)
      : producerListTail(nullptr), producerCount(0), initialBlockPoolIndex(0) {
    implicitProducerHashResizeInProgress.clear(std::memory_order_relaxed);
    populate_initial_implicit_producer_hash();
    populate_initial_block_list(capacity);

#ifdef TMC_MOODYCAMEL_QUEUE_INTERNAL_DEBUG
    // Track all the producers using a fully-resolved typed list for
    // each kind; this makes it possible to debug them starting from
    // the root queue object (otherwise wacky casts are needed that
    // don't compile in the debugger's expression evaluator).
    implicitProducers.store(nullptr, std::memory_order_relaxed);
#endif
  }

  // Note: The queue should not be accessed concurrently while it's
  // being deleted. It's up to the user to synchronize this.
  // This method is not thread safe.
  ~ConcurrentQueue() {
    // Destroy implicit producers
    auto ptr = producerListTail.load(std::memory_order_relaxed);
    while (ptr != nullptr) {
      auto next = ptr->next_prod();
      delete ptr;
      ptr = next;
    }

    // Destroy implicit producer hash tables
    auto hash = implicitProducerHash.load(std::memory_order_relaxed);
    while (hash != nullptr) {
      auto prev = hash->prev;
      if (prev != nullptr) { // The last hash is part of this object and was
                             // not allocated dynamically
        for (size_t i = 0; i != hash->capacity; ++i) {
          hash->entries[i].~ImplicitProducerKVP();
        }
        hash->~ImplicitProducerHash();
        (Traits::free)(hash);
      }
      hash = prev;
    }

    // Destroy global free list
    auto block = freeList.head_unsafe();
    while (block != nullptr) {
      auto next = block->freeListNext.load(std::memory_order_relaxed);
      if (block->dynamicallyAllocated) {
        delete block;
      }
      block = next;
    }

    // Destroy initial free list
    delete[] initialBlockPool;
  }

  // Disable copy and move
  ConcurrentQueue(ConcurrentQueue const&) = delete;
  ConcurrentQueue& operator=(ConcurrentQueue const&) = delete;
  ConcurrentQueue(ConcurrentQueue&& other) = delete;
  inline ConcurrentQueue& operator=(ConcurrentQueue&& other) = delete;

  // When used by ex_cpu, implicit producers may be external to the executor, or
  // they may be other threads within the same executor posting to a priority
  // that they cannot access.

  // Enqueues a single item via an implicit producer.
  template <typename U> inline void enqueue(U&& item) {
    auto producer = get_or_add_implicit_producer();
    producer->ConcurrentQueue::ImplicitProducer::enqueue(
      static_cast<U&&>(item)
    );
  }

  // Enqueues several items via an implicit producer.
  template <typename It> void enqueue_bulk(It itemFirst, size_t count) {
    auto producer = get_or_add_implicit_producer();
    producer->ConcurrentQueue::ImplicitProducer::enqueue_bulk(itemFirst, count);
  }

  // Equivalent of the original `try_dequeue_non_interleaved`
  TMC_FORCE_INLINE bool try_dequeue(T& item) {
    for (auto ptr = producerListTail.load(std::memory_order_acquire);
         ptr != nullptr; ptr = ptr->next_prod()) {
      if (ptr->dequeue(item)) {
        return true;
      }
    }
    return false;
  }

  // Returns an estimate of whether or not the queue is empty. This
  // estimate is only accurate if the queue has completely stabilized before it
  // is called (i.e. all enqueue and dequeue operations have completed and their
  // memory effects are visible on the calling thread, and no further operations
  // start while this method is being called). Thread-safe.
  bool empty() const {
    for (auto ptr = producerListTail.load(std::memory_order_seq_cst);
         ptr != nullptr; ptr = ptr->next_prod()) {
      if (ptr->size_approx() != 0) {
        return false;
      }
    }
    return true;
  }

  // Returns true if the underlying atomic variables used by
  // the queue are lock-free (they should be on most platforms).
  // Thread-safe.
  static constexpr bool is_lock_free() {
    return details::static_is_lock_free<bool>::value == 2 &&
           details::static_is_lock_free<size_t>::value == 2 &&
           details::static_is_lock_free<std::uint32_t>::value == 2 &&
           details::static_is_lock_free<index_t>::value == 2 &&
           details::static_is_lock_free<void*>::value == 2 &&
           details::static_is_lock_free<typename details::thread_id_converter<
             details::thread_id_t>::thread_id_numeric_size_t>::value == 2;
  }

private:
  struct ImplicitProducer;
  friend struct ImplicitProducer;
  friend class ConcurrentQueueTests;

  ///////////////////////////
  // Free list
  ///////////////////////////

  template <typename N> struct FreeListNode {
    FreeListNode() : freeListRefs(0), freeListNext(nullptr) {}

    std::atomic<std::uint32_t> freeListRefs;
    std::atomic<N*> freeListNext;
  };

  // A simple CAS-based lock-free free list. Not the fastest thing in the world
  // under heavy contention, but simple and correct (assuming nodes are never
  // freed until after the free list is destroyed), and fairly speedy under low
  // contention.
  template <typename N> // N must inherit FreeListNode or have the same fields
                        // (and initialization of them)
  struct FreeList {
    FreeList() noexcept : freeListHead(nullptr) {}
    FreeList(FreeList&& other) noexcept
        : freeListHead(other.freeListHead.load(std::memory_order_relaxed)) {
      other.freeListHead.store(nullptr, std::memory_order_relaxed);
    }

    FreeList(FreeList const&) = delete;
    FreeList& operator=(FreeList const&) = delete;

    inline void add(N* node) {
#ifdef MCDBGQ_NOLOCKFREE_FREELIST
      debug::DebugLock lock(mutex);
#endif
      // We know that the should-be-on-freelist bit is 0 at this point, so it's
      // safe to set it using a fetch_add
      if (node->freeListRefs.fetch_add(
            SHOULD_BE_ON_FREELIST, std::memory_order_acq_rel
          ) == 0) {
        // Oh look! We were the last ones referencing this node, and we know
        // we want to add it to the free list, so let's do it!
        add_knowing_refcount_is_zero(node);
      }
    }

    inline N* try_get() {
#ifdef MCDBGQ_NOLOCKFREE_FREELIST
      debug::DebugLock lock(mutex);
#endif
      auto head = freeListHead.load(std::memory_order_acquire);
      while (head != nullptr) {
        auto prevHead = head;
        auto refs = head->freeListRefs.load(std::memory_order_relaxed);
        if ((refs & REFS_MASK) == 0 ||
            !head->freeListRefs.compare_exchange_strong(
              refs, refs + 1, std::memory_order_acquire
            )) {
          head = freeListHead.load(std::memory_order_acquire);
          continue;
        }

        // Good, reference count has been incremented (it wasn't at zero), which
        // means we can read the next and not worry about it changing between
        // now and the time we do the CAS
        auto next = head->freeListNext.load(std::memory_order_relaxed);
        if (freeListHead.compare_exchange_strong(
              head, next, std::memory_order_acquire, std::memory_order_relaxed
            )) {
          // Yay, got the node. This means it was on the list, which means
          // shouldBeOnFreeList must be false no matter the refcount (because
          // nobody else knows it's been taken off yet, it can't have been put
          // back on).
          assert(
            (head->freeListRefs.load(std::memory_order_relaxed) &
             SHOULD_BE_ON_FREELIST) == 0
          );

          // Decrease refcount twice, once for our ref, and once for the list's
          // ref
          head->freeListRefs.fetch_sub(2, std::memory_order_release);
          return head;
        }

        // OK, the head must have changed on us, but we still need to decrease
        // the refcount we increased. Note that we don't need to release any
        // memory effects, but we do need to ensure that the reference count
        // decrement happens-after the CAS on the head.
        refs = prevHead->freeListRefs.fetch_sub(1, std::memory_order_acq_rel);
        if (refs == SHOULD_BE_ON_FREELIST + 1) {
          add_knowing_refcount_is_zero(prevHead);
        }
      }

      return nullptr;
    }

    // Useful for traversing the list when there's no contention (e.g. to
    // destroy remaining nodes)
    N* head_unsafe() const {
      return freeListHead.load(std::memory_order_relaxed);
    }

  private:
    inline void add_knowing_refcount_is_zero(N* node) {
      // Since the refcount is zero, and nobody can increase it once it's zero
      // (except us, and we run only one copy of this method per node at a time,
      // i.e. the single thread case), then we know we can safely change the
      // next pointer of the node; however, once the refcount is back above
      // zero, then other threads could increase it (happens under heavy
      // contention, when the refcount goes to zero in between a load and a
      // refcount increment of a node in try_get, then back up to something
      // non-zero, then the refcount increment is done by the other thread) --
      // so, if the CAS to add the node to the actual list fails, decrease the
      // refcount and leave the add operation to the next thread who puts the
      // refcount back at zero (which could be us, hence the loop).
      auto head = freeListHead.load(std::memory_order_relaxed);
      while (true) {
        node->freeListNext.store(head, std::memory_order_relaxed);
        node->freeListRefs.store(1, std::memory_order_release);
        if (!freeListHead.compare_exchange_strong(
              head, node, std::memory_order_release, std::memory_order_relaxed
            )) {
          // Hmm, the add failed, but we can only try again when the refcount
          // goes back to zero
          if (node->freeListRefs.fetch_add(
                SHOULD_BE_ON_FREELIST - 1, std::memory_order_acq_rel
              ) == 1) {
            continue;
          }
        }
        return;
      }
    }

  private:
    // Implemented like a stack, but where node order doesn't matter (nodes are
    // inserted out of order under contention)
    std::atomic<N*> freeListHead;

    static const std::uint32_t REFS_MASK = 0x7FFFFFFF;
    static const std::uint32_t SHOULD_BE_ON_FREELIST = 0x80000000;

#ifdef MCDBGQ_NOLOCKFREE_FREELIST
    debug::DebugMutex mutex;
#endif
  };

  ///////////////////////////
  // Block
  ///////////////////////////

  struct Block {
    Block()
        : next(nullptr), elementsCompletelyDequeued(0), freeListRefs(0),
          freeListNext(nullptr), dynamicallyAllocated(true) {
      for (size_t i = 0; i < BLOCK_EMPTY_ARRAY_SIZE; ++i) {
        emptyFlags[i] = BLOCK_EMPTY_MASK;
      }
#ifdef MCDBGQ_TRACKMEM
      owner = nullptr;
#endif
    }

    inline bool is_empty() const {

      // Check counter
      if (elementsCompletelyDequeued.load(std::memory_order_relaxed) ==
          PRODUCER_BLOCK_SIZE) {
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
      }
      assert(
        elementsCompletelyDequeued.load(std::memory_order_relaxed) <=
        PRODUCER_BLOCK_SIZE
      );
      return false;
    }

    // Returns true if the block is now empty
    inline bool set_empty([[maybe_unused]] index_t i) {
      // Increment counter
      auto prevVal =
        elementsCompletelyDequeued.fetch_add(1, std::memory_order_acq_rel);
      assert(prevVal < PRODUCER_BLOCK_SIZE);
      return prevVal == BLOCK_MASK;
    }

    inline void reset_empty() {
      // Reset counter
      elementsCompletelyDequeued.store(0, std::memory_order_relaxed);
    }

    inline T* operator[](index_t idx) TMC_MOODYCAMEL_NOEXCEPT TMC_LIFETIMEBOUND {
      size_t raw_off =
        static_cast<size_t>(idx & static_cast<index_t>(BLOCK_MASK));
      if constexpr (ELEM_INTERLEAVING > 1) {
        size_t off_unaffected = raw_off & ~ELEM_INTERLEAVING_ALL_MASK;
        size_t il_bits = raw_off & ELEM_INTERLEAVING_ALL_MASK;
        size_t low_bits = il_bits & ELEM_INTERLEAVING_MASK;
        size_t high_bits = il_bits / ELEM_INTERLEAVING;
        size_t low_bits_in_place = low_bits * ELEMS_PER_CACHELINE;
        size_t off = off_unaffected | high_bits | low_bits_in_place;
        return static_cast<T*>(static_cast<void*>(elements)) + off;
      } else {
        return static_cast<T*>(static_cast<void*>(elements)) + raw_off;
      }
    }

  private:
    static_assert(
      std::alignment_of<T>::value <= sizeof(T),
      "The queue does not support types with an alignment greater "
      "than their size at this time"
    );
    TMC_MOODYCAMEL_ALIGNED_TYPE_LIKE(char[sizeof(T) * PRODUCER_BLOCK_SIZE], T)
    elements;

  public:
    TMC_DISABLE_WARNING_PADDED_BEGIN
    alignas(
      TMC_CACHE_LINE_SIZE
    ) std::atomic<size_t> emptyFlags[BLOCK_EMPTY_ARRAY_SIZE];
    TMC_DISABLE_WARNING_PADDED_END
    Block* next;
    std::atomic<size_t> elementsCompletelyDequeued;

  public:
    std::atomic<std::uint32_t> freeListRefs;
    std::atomic<Block*> freeListNext;
    bool dynamicallyAllocated; // Perhaps a better name for this would be
                               // 'isNotPartOfInitialBlockPool'

#ifdef MCDBGQ_TRACKMEM
    void* owner;
#endif
  };
  static_assert(
    std::alignment_of<Block>::value >= std::alignment_of<T>::value,
    "Internal error: Blocks must be at least as aligned as the "
    "type they are wrapping"
  );

#ifdef MCDBGQ_TRACKMEM
public:
  struct MemStats;

private:
#endif

private:
  //////////////////////////////////
  // Implicit queue
  //////////////////////////////////

  struct alignas(TMC_CACHE_LINE_SIZE) ImplicitProducer {
    ImplicitProducer(ConcurrentQueue* parent_ TMC_LIFETIMEBOUND)
        : next(nullptr), inactive(false), tailIndex(0), headIndex(0),
          dequeueOptimisticCount(0), dequeueOvercommit(0), tailBlock(nullptr),
          parent(parent_), nextBlockIndexCapacity(IMPLICIT_INITIAL_INDEX_SIZE),
          blockIndex(nullptr) {
      new_block_index();
    }

    ~ImplicitProducer() {
      // Note that since we're in the destructor we can assume that all
      // enqueue/dequeue operations completed already; this means that all
      // undequeued elements are placed contiguously across contiguous blocks,
      // and that only the first and last remaining blocks can be only partially
      // empty (all other remaining blocks must be completely full).

      // Unregister ourselves for thread termination notification
      if (!this->inactive.load(std::memory_order_relaxed)) {
        details::ThreadExitNotifier::unsubscribe(&threadExitListener);
      }

      // Destroy all remaining elements!
      auto tail = this->tailIndex.load(std::memory_order_relaxed);
      auto index = this->headIndex.load(std::memory_order_relaxed);
      Block* block = nullptr;
      assert(index == tail || details::circular_less_than(index, tail));
      bool forceFreeLastBlock =
        index != tail; // If we enter the loop, then the last (tail) block
                       // will not be freed
      while (index != tail) {
        if ((index & static_cast<index_t>(BLOCK_MASK)) == 0 ||
            block == nullptr) {
          if (block != nullptr) {
            // Free the old block
            this->parent->add_block_to_free_list(block);
          }

          block = get_block_index_entry_for_index(index)->value.load(
            std::memory_order_relaxed
          );
        }

        ((*block)[index])->~T();
        ++index;
      }
      // Even if the queue is empty, there's still one block that's not on the
      // free list (unless the head index reached the end of it, in which case
      // the tail will be poised to create a new block).
      if (this->tailBlock != nullptr &&
          (forceFreeLastBlock ||
           (tail & static_cast<index_t>(BLOCK_MASK)) != 0)) {
        this->parent->add_block_to_free_list(this->tailBlock);
      }

      // Destroy block index
      auto localBlockIndex = blockIndex.load(std::memory_order_relaxed);
      if (localBlockIndex != nullptr) {
        for (size_t i = 0; i != localBlockIndex->capacity; ++i) {
          localBlockIndex->index[i]->~BlockIndexEntry();
        }
        do {
          auto prev = localBlockIndex->prev;
          localBlockIndex->~BlockIndexHeader();
          (Traits::free)(localBlockIndex);
          localBlockIndex = prev;
        } while (localBlockIndex != nullptr);
      }
    }

    template <typename U> inline void enqueue(U&& element) {
      index_t currentTailIndex =
        this->tailIndex.load(std::memory_order_relaxed);
      index_t newTailIndex = 1 + currentTailIndex;
      if ((currentTailIndex & static_cast<index_t>(BLOCK_MASK)) == 0) {
        // We reached the end of a block, start a new one
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
        debug::DebugLock lock(mutex);
#endif
        // Find out where we'll be inserting this block in the block index
        BlockIndexEntry* idxEntry;
        insert_block_index_entry(idxEntry, currentTailIndex);

        // Get ahold of a new block
        auto newBlock = this->parent->ConcurrentQueue::requisition_block();
#ifdef MCDBGQ_TRACKMEM
        newBlock->owner = this;
#endif
        newBlock->reset_empty();

        if constexpr (!TMC_MOODYCAMEL_NOEXCEPT_CTOR(new (
                        static_cast<T*>(nullptr)
                      ) T(static_cast<U&&>(element)))) {
          // May throw, try to insert now before we publish the fact that we
          // have this new block
          TMC_MOODYCAMEL_TRY {
            new ((*newBlock)[currentTailIndex]) T(static_cast<U&&>(element));
          }
          TMC_MOODYCAMEL_CATCH(...) {
            rewind_block_index_tail();
            idxEntry->value.store(nullptr, std::memory_order_relaxed);
            this->parent->add_block_to_free_list(newBlock);
            TMC_MOODYCAMEL_RETHROW;
          }
        }

        // Insert the new block into the index
        idxEntry->value.store(newBlock, std::memory_order_relaxed);

        this->tailBlock = newBlock;

        if constexpr (!TMC_MOODYCAMEL_NOEXCEPT_CTOR(new (
                        static_cast<T*>(nullptr)
                      ) T(static_cast<U&&>(element)))) {
          this->tailIndex.store(newTailIndex, std::memory_order_release);
          return;
        }
      }

      // Enqueue
      new ((*this->tailBlock)[currentTailIndex]) T(static_cast<U&&>(element));

      this->tailIndex.store(newTailIndex, std::memory_order_release);
    }

    template <typename U> bool dequeue(U& element) {
      // See ExplicitProducer::dequeue for rationale and explanation
      index_t tail = this->tailIndex.load(std::memory_order_relaxed);
      index_t overcommit =
        this->dequeueOvercommit.load(std::memory_order_relaxed);
      if (!details::circular_less_than<index_t>(
            this->dequeueOptimisticCount.load(std::memory_order_relaxed) -
              overcommit,
            tail
          )) {
        return false;
      }
      std::atomic_thread_fence(std::memory_order_acquire);

      index_t myDequeueCount =
        this->dequeueOptimisticCount.fetch_add(1, std::memory_order_relaxed);
      tail = this->tailIndex.load(std::memory_order_acquire);
      if (!details::circular_less_than<index_t>(
            myDequeueCount - overcommit, tail
          )) {
        this->dequeueOvercommit.fetch_add(1, std::memory_order_release);
        return false;
      }
      index_t index = this->headIndex.fetch_add(1, std::memory_order_acq_rel);

      // Determine which block the element is in
      auto entry = get_block_index_entry_for_index(index);

      // Dequeue
      auto block = entry->value.load(std::memory_order_relaxed);
      T& el = *((*block)[index]);

      if constexpr (!TMC_MOODYCAMEL_NOEXCEPT_ASSIGN(
                      element = static_cast<T&&>(el)
                    )) {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
        // Note: Acquiring the mutex with every dequeue instead of only when
        // a block is released is very sub-optimal, but it is, after all,
        // purely debug code.
        debug::DebugLock lock(producer->mutex);
#endif
        struct Guard {
          Block* block;
          index_t index;
          BlockIndexEntry* entry;
          ConcurrentQueue* parent;

          ~Guard() {
            (*block)[index]->~T();
            if (block->set_empty(index)) {
              entry->value.store(nullptr, std::memory_order_relaxed);
              parent->add_block_to_free_list(block);
            }
          }
        } guard = {block, index, entry, this->parent};

        element = static_cast<T&&>(el); // NOLINT
      } else {
        element = static_cast<T&&>(el); // NOLINT
        el.~T();                        // NOLINT

        if (block->set_empty(index)) {
          {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
            debug::DebugLock lock(mutex);
#endif
            // Add the block back into the global free pool (and remove from
            // block index)
            // TODO steal the entire block by swapping it with our explicit
            // producer block and releasing that block instead (earlier in
            // the function) if the number of tasks available is greater
            // than some threshold
            entry->value.store(nullptr, std::memory_order_relaxed);
          }
          this->parent->add_block_to_free_list(
            block
          ); // releases the above store
        }
      }

      return true;
    }

    template <typename It> void enqueue_bulk(It itemFirst, size_t count) {
      // static constexpr bool HasMoveConstructor = std::is_constructible_v<
      //   T, std::add_rvalue_reference_t<std::iter_value_t<It>>>;
      static constexpr bool HasNoexceptMoveConstructor =
        std::is_nothrow_constructible_v<
          T, std::add_rvalue_reference_t<std::iter_value_t<It>>>;

      static constexpr bool HasCopyConstructor = std::is_constructible_v<
        T, std::add_lvalue_reference_t<std::iter_value_t<It>>>;
      static constexpr bool HasNoexceptCopyConstructor =
        std::is_nothrow_constructible_v<
          T, std::add_lvalue_reference_t<std::iter_value_t<It>>>;

      // Prefer constructors in this order:
      // 1. Noexcept move constructor
      // 2. Noexcept copy constructor
      // 3. Copy constructor
      // 4. Move constructor

      // For 3. and 4., prefer copy constructor even if move constructor is
      // available because we may have to revert if there's an
      // exception.
      static constexpr bool UseMoveConstructor =
        HasNoexceptMoveConstructor || !HasCopyConstructor;

      static constexpr bool IsConstructorNoexcept =
        HasNoexceptMoveConstructor || HasNoexceptCopyConstructor;

      // First, we need to make sure we have enough room to enqueue all of the
      // elements; this means pre-allocating blocks and putting them in the
      // block index.

      // Note that the tailBlock we start off with may not be owned by us any
      // more; this happens if it was filled up exactly to the top (setting
      // tailIndex to the first index of the next block which is not yet
      // allocated), then dequeued completely (putting it on the free list)
      // before we enqueue again.
      index_t startTailIndex = this->tailIndex.load(std::memory_order_relaxed);
      auto startBlock = this->tailBlock;
      Block* firstAllocatedBlock = nullptr;
      auto endBlock = this->tailBlock;

      // Figure out how many blocks we'll need to allocate, and do so
      size_t blockBaseDiff =
        ((startTailIndex + count - 1) & ~static_cast<index_t>(BLOCK_MASK)) -
        ((startTailIndex - 1) & ~static_cast<index_t>(BLOCK_MASK));
      index_t currentTailIndex =
        (startTailIndex - 1) & ~static_cast<index_t>(BLOCK_MASK);
      if (blockBaseDiff > 0) {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
        debug::DebugLock lock(mutex);
#endif
        do {
          blockBaseDiff -= static_cast<index_t>(PRODUCER_BLOCK_SIZE);
          currentTailIndex += static_cast<index_t>(PRODUCER_BLOCK_SIZE);

          // Find out where we'll be inserting this block in the block index
          BlockIndexEntry* idxEntry =
            nullptr; // initialization here unnecessary but compiler can't
                     // always tell
          Block* newBlock;
          insert_block_index_entry(idxEntry, currentTailIndex);
          newBlock = this->parent->ConcurrentQueue::requisition_block();

#ifdef MCDBGQ_TRACKMEM
          newBlock->owner = this;
#endif
          newBlock->reset_empty();
          newBlock->next = nullptr;

          // Insert the new block into the index
          idxEntry->value.store(newBlock, std::memory_order_relaxed);

          // Store the chain of blocks so that we can find the blocks when we do
          // the actual enqueueing
          if ((startTailIndex & static_cast<index_t>(BLOCK_MASK)) != 0 ||
              firstAllocatedBlock != nullptr) {
            assert(this->tailBlock != nullptr);
            this->tailBlock->next = newBlock;
          }
          this->tailBlock = newBlock;
          endBlock = newBlock;
          firstAllocatedBlock =
            firstAllocatedBlock == nullptr ? newBlock : firstAllocatedBlock;
        } while (blockBaseDiff > 0);
      }

      // Enqueue, one block at a time
      index_t newTailIndex = startTailIndex + static_cast<index_t>(count);
      currentTailIndex = startTailIndex;
      this->tailBlock = startBlock;
      assert(
        (startTailIndex & static_cast<index_t>(BLOCK_MASK)) != 0 ||
        firstAllocatedBlock != nullptr || count == 0
      );
      if ((startTailIndex & static_cast<index_t>(BLOCK_MASK)) == 0 &&
          firstAllocatedBlock != nullptr) {
        this->tailBlock = firstAllocatedBlock;
      }
      while (true) {
        index_t stopIndex =
          (currentTailIndex & ~static_cast<index_t>(BLOCK_MASK)) +
          static_cast<index_t>(PRODUCER_BLOCK_SIZE);
        if (details::circular_less_than<index_t>(newTailIndex, stopIndex)) {
          stopIndex = newTailIndex;
        }

        if constexpr (IsConstructorNoexcept) {
          while (currentTailIndex != stopIndex) {
            if constexpr (UseMoveConstructor) {
              new ((*this->tailBlock)[currentTailIndex])
                T(std::move(*itemFirst));
            } else {
              new ((*this->tailBlock)[currentTailIndex])
                T(details::nomove(*itemFirst));
            }
            ++currentTailIndex;
            ++itemFirst;
          }
        } else {
          TMC_MOODYCAMEL_TRY {
            while (currentTailIndex != stopIndex) {
              if constexpr (UseMoveConstructor) {
                new ((*this->tailBlock)[currentTailIndex])
                  T(std::move(*itemFirst));
              } else {
                new ((*this->tailBlock)[currentTailIndex])
                  T(details::nomove(*itemFirst));
              }
              ++currentTailIndex;
              ++itemFirst;
            }
          }
          TMC_MOODYCAMEL_CATCH(...) {
            auto constructedStopIndex = currentTailIndex;
            auto lastBlockEnqueued = this->tailBlock;

            if (!details::is_trivially_destructible<T>::value) {
              auto block = startBlock;
              if ((startTailIndex & static_cast<index_t>(BLOCK_MASK)) == 0) {
                block = firstAllocatedBlock;
              }
              currentTailIndex = startTailIndex;
              while (true) {
                stopIndex =
                  (currentTailIndex & ~static_cast<index_t>(BLOCK_MASK)) +
                  static_cast<index_t>(PRODUCER_BLOCK_SIZE);
                if (details::circular_less_than<index_t>(
                      constructedStopIndex, stopIndex
                    )) {
                  stopIndex = constructedStopIndex;
                }
                while (currentTailIndex != stopIndex) {
                  (*block)[currentTailIndex]->~T();
                  ++currentTailIndex;
                }
                if (block == lastBlockEnqueued) {
                  break;
                }
                block = block->next;
              }
            }

            currentTailIndex =
              (startTailIndex - 1) & ~static_cast<index_t>(BLOCK_MASK);
            for (auto block = firstAllocatedBlock; block != nullptr;
                 block = block->next) {
              currentTailIndex += static_cast<index_t>(PRODUCER_BLOCK_SIZE);
              auto idxEntry = get_block_index_entry_for_index(currentTailIndex);
              idxEntry->value.store(nullptr, std::memory_order_relaxed);
              rewind_block_index_tail();
            }
            this->parent->add_blocks_to_free_list(firstAllocatedBlock);
            this->tailBlock = startBlock;
            TMC_MOODYCAMEL_RETHROW;
          }
        }

        if (this->tailBlock == endBlock) {
          assert(currentTailIndex == newTailIndex);
          break;
        }
        this->tailBlock = this->tailBlock->next;
      }
      this->tailIndex.store(newTailIndex, std::memory_order_release);
    }

    template <typename It> size_t dequeue_bulk(It& itemFirst, size_t max) {
      auto tail = this->tailIndex.load(std::memory_order_relaxed);
      auto overcommit = this->dequeueOvercommit.load(std::memory_order_relaxed);
      auto desiredCount = static_cast<size_t>(
        tail - (this->dequeueOptimisticCount.load(std::memory_order_relaxed) -
                overcommit)
      );
      if (details::circular_less_than<size_t>(0, desiredCount)) {
        desiredCount = desiredCount < max ? desiredCount : max;
        std::atomic_thread_fence(std::memory_order_acquire);

        auto myDequeueCount = this->dequeueOptimisticCount.fetch_add(
          desiredCount, std::memory_order_relaxed
        );

        tail = this->tailIndex.load(std::memory_order_acquire);
        auto actualCount =
          static_cast<size_t>(tail - (myDequeueCount - overcommit));
        if (details::circular_less_than<size_t>(0, actualCount)) {
          actualCount = desiredCount < actualCount ? desiredCount : actualCount;
          if (actualCount < desiredCount) {
            this->dequeueOvercommit.fetch_add(
              desiredCount - actualCount, std::memory_order_release
            );
          }

          // Get the first index. Note that since there's guaranteed to be at
          // least actualCount elements, this will never exceed tail.
          auto firstIndex =
            this->headIndex.fetch_add(actualCount, std::memory_order_acq_rel);

          // Iterate the blocks and dequeue
          auto index = firstIndex;
          BlockIndexHeader* localBlockIndex;
          auto indexIndex =
            get_block_index_index_for_index(index, localBlockIndex);
          do {
            auto blockStartIndex = index;
            index_t endIndex = (index & ~static_cast<index_t>(BLOCK_MASK)) +
                               static_cast<index_t>(PRODUCER_BLOCK_SIZE);
            endIndex =
              details::circular_less_than<index_t>(
                firstIndex + static_cast<index_t>(actualCount), endIndex
              )
                ? firstIndex + static_cast<index_t>(actualCount)
                : endIndex;

            auto entry = localBlockIndex->index[indexIndex];
            auto block = entry->value.load(std::memory_order_relaxed);
            if constexpr (TMC_MOODYCAMEL_NOEXCEPT_ASSIGN(
                            details::deref_noexcept(itemFirst) =
                              static_cast<T&&>((*(*block)[index]))
                          )) {
              while (index != endIndex) {
                T& el = *((*block)[index]);
                *itemFirst = static_cast<T&&>(el);
                el.~T();
                ++index;
                ++itemFirst;
              }
            } else {
              TMC_MOODYCAMEL_TRY {
                while (index != endIndex) {
                  T& el = *((*block)[index]);
                  *itemFirst = static_cast<T&&>(el);
                  ++itemFirst;
                  el.~T();
                  ++index;
                }
              }
              TMC_MOODYCAMEL_CATCH(...) {
                do {
                  entry = localBlockIndex->index[indexIndex];
                  block = entry->value.load(std::memory_order_relaxed);
                  while (index != endIndex) {
                    (*block)[index]->~T();
                    ++index;
                  }

                  if (block->set_many_empty(
                        blockStartIndex,
                        static_cast<size_t>(endIndex - blockStartIndex)
                      )) {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
                    debug::DebugLock lock(mutex);
#endif
                    entry->value.store(nullptr, std::memory_order_relaxed);
                    this->parent->add_block_to_free_list(block);
                  }
                  indexIndex =
                    (indexIndex + 1) & (localBlockIndex->capacity - 1);

                  blockStartIndex = index;
                  endIndex = (index & ~static_cast<index_t>(BLOCK_MASK)) +
                             static_cast<index_t>(PRODUCER_BLOCK_SIZE);
                  endIndex =
                    details::circular_less_than<index_t>(
                      firstIndex + static_cast<index_t>(actualCount), endIndex
                    )
                      ? firstIndex + static_cast<index_t>(actualCount)
                      : endIndex;
                } while (index != firstIndex + actualCount);

                TMC_MOODYCAMEL_RETHROW;
              }
            }
            if (block->set_many_empty(
                  blockStartIndex,
                  static_cast<size_t>(endIndex - blockStartIndex)
                )) {
              {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
                debug::DebugLock lock(mutex);
#endif
                // Note that the set_many_empty above did a release, meaning
                // that anybody who acquires the block we're about to free can
                // use it safely since our writes (and reads!) will have
                // happened-before then.
                entry->value.store(nullptr, std::memory_order_relaxed);
              }
              this->parent->add_block_to_free_list(
                block
              ); // releases the above store
            }
            indexIndex = (indexIndex + 1) & (localBlockIndex->capacity - 1);
          } while (index != firstIndex + actualCount);

          return actualCount;
        } else {
          this->dequeueOvercommit.fetch_add(
            desiredCount, std::memory_order_release
          );
        }
      }

      return 0;
    }

    inline size_t size_approx() const {
      auto tail = tailIndex.load(std::memory_order_relaxed);
      auto head = headIndex.load(std::memory_order_relaxed);
      return details::circular_less_than(head, tail)
               ? static_cast<size_t>(tail - head)
               : 0;
    }

    inline ImplicitProducer* next_prod() const { return next; }

  private:
    // The block size must be > 1, so any number with the low bit set is an
    // invalid block base index
    static const index_t INVALID_BLOCK_BASE = 1;

    struct BlockIndexEntry {
      std::atomic<index_t> key;
      std::atomic<Block*> value;
    };

    struct BlockIndexHeader {
      size_t capacity;
      std::atomic<size_t> tail;
      BlockIndexEntry* entries;
      BlockIndexEntry** index;
      BlockIndexHeader* prev;
    };

    inline void insert_block_index_entry(
      BlockIndexEntry*& idxEntry, index_t blockStartIndex
    ) {
      auto localBlockIndex =
        blockIndex.load(std::memory_order_relaxed); // We're the only writer
                                                    // thread, relaxed is OK
      size_t newTail =
        (localBlockIndex->tail.load(std::memory_order_relaxed) + 1) &
        (localBlockIndex->capacity - 1);
      idxEntry = localBlockIndex->index[newTail];
      if (idxEntry->key.load(std::memory_order_relaxed) == INVALID_BLOCK_BASE ||
          idxEntry->value.load(std::memory_order_relaxed) == nullptr) {

        idxEntry->key.store(blockStartIndex, std::memory_order_relaxed);
        localBlockIndex->tail.store(newTail, std::memory_order_release);
        return;
      }

      // No room in the old block index, try to allocate another one!
      new_block_index();
      localBlockIndex = blockIndex.load(std::memory_order_relaxed);
      newTail = (localBlockIndex->tail.load(std::memory_order_relaxed) + 1) &
                (localBlockIndex->capacity - 1);
      idxEntry = localBlockIndex->index[newTail];
      assert(
        idxEntry->key.load(std::memory_order_relaxed) == INVALID_BLOCK_BASE
      );
      idxEntry->key.store(blockStartIndex, std::memory_order_relaxed);
      localBlockIndex->tail.store(newTail, std::memory_order_release);
    }

    inline void rewind_block_index_tail() {
      auto localBlockIndex = blockIndex.load(std::memory_order_relaxed);
      localBlockIndex->tail.store(
        (localBlockIndex->tail.load(std::memory_order_relaxed) - 1) &
          (localBlockIndex->capacity - 1),
        std::memory_order_relaxed
      );
    }

    inline BlockIndexEntry*
    get_block_index_entry_for_index(index_t index) const {
      BlockIndexHeader* localBlockIndex;
      auto idx = get_block_index_index_for_index(index, localBlockIndex);
      return localBlockIndex->index[idx];
    }

    inline size_t get_block_index_index_for_index(
      index_t index, BlockIndexHeader*& localBlockIndex
    ) const {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
      debug::DebugLock lock(mutex);
#endif
      index &= ~static_cast<index_t>(BLOCK_MASK);
      localBlockIndex = blockIndex.load(std::memory_order_acquire);
      auto tail = localBlockIndex->tail.load(std::memory_order_acquire);
      auto tailBase =
        localBlockIndex->index[tail]->key.load(std::memory_order_relaxed);
      assert(tailBase != INVALID_BLOCK_BASE);
      // Note: Must use division instead of shift because the index may wrap
      // around, causing a negative offset, whose negativity we want to preserve
      auto offset = static_cast<size_t>(
        static_cast<typename std::make_signed<index_t>::type>(
          index - tailBase
        ) /
        static_cast<typename std::make_signed<index_t>::type>(
          PRODUCER_BLOCK_SIZE
        )
      );
      size_t idx = (tail + offset) & (localBlockIndex->capacity - 1);
      assert(
        localBlockIndex->index[idx]->key.load(std::memory_order_relaxed) ==
          index &&
        localBlockIndex->index[idx]->value.load(std::memory_order_relaxed) !=
          nullptr
      );
      return idx;
    }

    void new_block_index() {
      auto prev = blockIndex.load(std::memory_order_relaxed);
      size_t prevCapacity = prev == nullptr ? 0 : prev->capacity;
      auto entryCount = prev == nullptr ? nextBlockIndexCapacity : prevCapacity;
      auto raw = Traits::malloc(
        sizeof(BlockIndexHeader) + std::alignment_of<BlockIndexEntry>::value -
        1 + sizeof(BlockIndexEntry) * entryCount +
        std::alignment_of<BlockIndexEntry*>::value - 1 +
        sizeof(BlockIndexEntry*) * nextBlockIndexCapacity
      );

      auto header = new (raw) BlockIndexHeader;
      auto entries = reinterpret_cast<BlockIndexEntry*>(
        details::align_for<BlockIndexEntry>(raw + sizeof(BlockIndexHeader))
      );
      auto index = reinterpret_cast<BlockIndexEntry**>(
        details::align_for<BlockIndexEntry*>(
          reinterpret_cast<std::byte*>(entries) +
          sizeof(BlockIndexEntry) * entryCount
        )
      );
      if (prev != nullptr) {
        auto prevTail = prev->tail.load(std::memory_order_relaxed);
        auto prevPos = prevTail;
        size_t i = 0;
        do {
          prevPos = (prevPos + 1) & (prev->capacity - 1);
          index[i] = prev->index[prevPos];
          ++i;
        } while (prevPos != prevTail);
        assert(i == prevCapacity);
      }
      for (size_t i = 0; i != entryCount; ++i) {
        new (entries + i) BlockIndexEntry;
        entries[i].key.store(INVALID_BLOCK_BASE, std::memory_order_relaxed);
        index[prevCapacity + i] = entries + i;
      }
      header->prev = prev;
      header->entries = entries;
      header->index = index;
      header->capacity = nextBlockIndexCapacity;
      header->tail.store(
        (prevCapacity - 1) & (nextBlockIndexCapacity - 1),
        std::memory_order_relaxed
      );

      blockIndex.store(header, std::memory_order_release);

      nextBlockIndexCapacity <<= 1;
    }

  public:
    ImplicitProducer* next;
    std::atomic<bool> inactive;

  private:
    std::atomic<index_t> tailIndex; // Where to enqueue to next
    std::atomic<index_t> headIndex; // Where to dequeue from next

    std::atomic<index_t> dequeueOptimisticCount;
    std::atomic<index_t> dequeueOvercommit;

    Block* tailBlock;

  public:
    ConcurrentQueue* parent;

  private:
    size_t nextBlockIndexCapacity;
    std::atomic<BlockIndexHeader*> blockIndex;

  public:
    details::ThreadExitListener threadExitListener;

  private:
#ifdef TMC_MOODYCAMEL_QUEUE_INTERNAL_DEBUG
  public:
    ImplicitProducer* nextImplicitProducer;

  private:
#endif

#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODBLOCKINDEX
    mutable debug::DebugMutex mutex;
#endif
#ifdef MCDBGQ_TRACKMEM
    friend struct MemStats;
#endif
    TMC_DISABLE_WARNING_PADDED_BEGIN
  };
  TMC_DISABLE_WARNING_PADDED_END

  //////////////////////////////////
  // Block pool manipulation
  //////////////////////////////////

  void populate_initial_block_list(size_t blockCount) {
    initialBlockPoolSize = blockCount;
    if (initialBlockPoolSize == 0) {
      initialBlockPool = nullptr;
      return;
    }

    initialBlockPool = new Block[blockCount];
    for (size_t i = 0; i < initialBlockPoolSize; ++i) {
      initialBlockPool[i].dynamicallyAllocated = false;
    }
  }

  inline Block* try_get_block_from_initial_pool() {
    if (initialBlockPoolIndex.load(std::memory_order_relaxed) >=
        initialBlockPoolSize) {
      return nullptr;
    }

    auto index = initialBlockPoolIndex.fetch_add(1, std::memory_order_relaxed);

    return index < initialBlockPoolSize ? (initialBlockPool + index) : nullptr;
  }

  inline void add_block_to_free_list(Block* block) {
#ifdef MCDBGQ_TRACKMEM
    block->owner = nullptr;
#endif
    if (!Traits::RECYCLE_ALLOCATED_BLOCKS && block->dynamicallyAllocated) {
      delete block;
    } else {
      freeList.add(block);
    }
  }

  inline void add_blocks_to_free_list(Block* block) {
    while (block != nullptr) {
      auto next = block->next;
      add_block_to_free_list(block);
      block = next;
    }
  }

  inline Block* try_get_block_from_free_list() { return freeList.try_get(); }

  // Gets a free block from one of the memory pools, or allocates a new one (if
  // applicable)
  inline Block* requisition_block() {
    auto block = try_get_block_from_initial_pool();
    if (block != nullptr) {
      return block;
    }

    block = try_get_block_from_free_list();
    if (block != nullptr) {
      return block;
    }

    return new Block;
  }

#ifdef MCDBGQ_TRACKMEM
public:
  struct MemStats {
    size_t allocatedBlocks;
    size_t usedBlocks;
    size_t freeBlocks;
    size_t ownedBlocksExplicit;
    size_t ownedBlocksImplicit;
    size_t implicitProducers;
    size_t explicitProducers;
    size_t elementsEnqueued;
    size_t blockClassBytes;
    size_t queueClassBytes;
    size_t implicitBlockIndexBytes;
    size_t explicitBlockIndexBytes;

    friend class ConcurrentQueue;

  private:
    static MemStats getFor(ConcurrentQueue* q) {
      MemStats stats = {0};

      stats.elementsEnqueued = q->size_approx();

      auto block = q->freeList.head_unsafe();
      while (block != nullptr) {
        ++stats.allocatedBlocks;
        ++stats.freeBlocks;
        block = block->freeListNext.load(std::memory_order_relaxed);
      }

      for (auto ptr = q->producerListTail.load(std::memory_order_acquire);
           ptr != nullptr; ptr = ptr->next_prod()) {
        bool implicit = dynamic_cast<ImplicitProducer*>(ptr) != nullptr;
        stats.implicitProducers += implicit ? 1 : 0;
        stats.explicitProducers += implicit ? 0 : 1;

        if (implicit) {
          auto prod = static_cast<ImplicitProducer*>(ptr);
          stats.queueClassBytes += sizeof(ImplicitProducer);
          auto head = prod->headIndex.load(std::memory_order_relaxed);
          auto tail = prod->tailIndex.load(std::memory_order_relaxed);
          auto hash = prod->blockIndex.load(std::memory_order_relaxed);
          if (hash != nullptr) {
            for (size_t i = 0; i != hash->capacity; ++i) {
              if (hash->index[i]->key.load(std::memory_order_relaxed) !=
                    ImplicitProducer::INVALID_BLOCK_BASE &&
                  hash->index[i]->value.load(std::memory_order_relaxed) !=
                    nullptr) {
                ++stats.allocatedBlocks;
                ++stats.ownedBlocksImplicit;
              }
            }
            stats.implicitBlockIndexBytes +=
              hash->capacity *
              sizeof(typename ImplicitProducer::BlockIndexEntry);
            for (; hash != nullptr; hash = hash->prev) {
              stats.implicitBlockIndexBytes +=
                sizeof(typename ImplicitProducer::BlockIndexHeader) +
                hash->capacity *
                  sizeof(typename ImplicitProducer::BlockIndexEntry*);
            }
          }
          for (; details::circular_less_than<index_t>(head, tail);
               head += PRODUCER_BLOCK_SIZE) {
            // auto block = prod->get_block_index_entry_for_index(head);
            ++stats.usedBlocks;
          }
        } else {
          auto prod = static_cast<ExplicitProducer*>(ptr);
          stats.queueClassBytes += sizeof(ExplicitProducer);
          auto tailBlock = prod->tailBlock;
          bool wasNonEmpty = false;
          if (tailBlock != nullptr) {
            auto block = tailBlock;
            do {
              ++stats.allocatedBlocks;
              if (!block->ConcurrentQueue::Block::template is_empty<
                    explicit_context>() ||
                  wasNonEmpty) {
                ++stats.usedBlocks;
                wasNonEmpty = wasNonEmpty || block != tailBlock;
              }
              ++stats.ownedBlocksExplicit;
              block = block->next;
            } while (block != tailBlock);
          }
          auto index = prod->blockIndex.load(std::memory_order_relaxed);
          while (index != nullptr) {
            stats.explicitBlockIndexBytes +=
              sizeof(typename ExplicitProducer::BlockIndexHeader) +
              index->size * sizeof(typename ExplicitProducer::BlockIndexEntry);
            index = static_cast<typename ExplicitProducer::BlockIndexHeader*>(
              index->prev
            );
          }
        }
      }

      auto freeOnInitialPool =
        q->initialBlockPoolIndex.load(std::memory_order_relaxed) >=
            q->initialBlockPoolSize
          ? 0
          : q->initialBlockPoolSize -
              q->initialBlockPoolIndex.load(std::memory_order_relaxed);
      stats.allocatedBlocks += freeOnInitialPool;
      stats.freeBlocks += freeOnInitialPool;

      stats.blockClassBytes = sizeof(Block) * stats.allocatedBlocks;
      stats.queueClassBytes += sizeof(ConcurrentQueue);

      return stats;
    }
  };

  // For debugging only. Not thread-safe.
  MemStats getMemStats() { return MemStats::getFor(this); }

private:
  friend struct MemStats;
#endif

  //////////////////////////////////
  // Producer list manipulation
  //////////////////////////////////

  ImplicitProducer* recycle_or_create_producer() {
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODHASH
    debug::DebugLock lock(implicitProdMutex);
#endif
    // Try to re-use one first
    for (auto ptr = producerListTail.load(std::memory_order_acquire);
         ptr != nullptr; ptr = ptr->next_prod()) {
      if (ptr->inactive.load(std::memory_order_relaxed)) {
        bool expected = true;
        if (ptr->inactive.compare_exchange_strong(
              expected, /* desired */ false, std::memory_order_acquire,
              std::memory_order_relaxed
            )) {
          // We caught one! It's been marked as activated, the caller can have
          // it
          return ptr;
        }
      }
    }

    return add_producer(new ImplicitProducer(this));
  }

  ImplicitProducer* add_producer(ImplicitProducer* producer TMC_LIFETIMEBOUND) {
    producerCount.fetch_add(1, std::memory_order_relaxed);

    // Add it to the lock-free list
    auto prevTail = producerListTail.load(std::memory_order_relaxed);
    do {
      producer->next = prevTail;
    } while (!producerListTail.compare_exchange_weak(
      prevTail, producer, std::memory_order_release, std::memory_order_relaxed
    ));

#ifdef TMC_MOODYCAMEL_QUEUE_INTERNAL_DEBUG
    if (producer->isExplicit) {
      auto prevTailExplicit = explicitProducers.load(std::memory_order_relaxed);
      do {
        static_cast<ExplicitProducer*>(producer)->nextExplicitProducer =
          prevTailExplicit;
      } while (!explicitProducers.compare_exchange_weak(
        prevTailExplicit, static_cast<ExplicitProducer*>(producer),
        std::memory_order_release, std::memory_order_relaxed
      ));
    } else {
      auto prevTailImplicit = implicitProducers.load(std::memory_order_relaxed);
      do {
        static_cast<ImplicitProducer*>(producer)->nextImplicitProducer =
          prevTailImplicit;
      } while (!implicitProducers.compare_exchange_weak(
        prevTailImplicit, static_cast<ImplicitProducer*>(producer),
        std::memory_order_release, std::memory_order_relaxed
      ));
    }
#endif

    return producer;
  }

  //////////////////////////////////
  // Implicit producer hash
  //////////////////////////////////

  struct ImplicitProducerKVP {
    std::atomic<details::thread_id_t> key;
    ImplicitProducer* value; // No need for atomicity since it's only read by
                             // the thread that sets it in the first place

    ImplicitProducerKVP() : value(nullptr) {}

    ImplicitProducerKVP(ImplicitProducerKVP&& other) = delete;

    inline ImplicitProducerKVP& operator=(ImplicitProducerKVP&& other) = delete;
  };

  struct ImplicitProducerHash {
    size_t capacity;
    ImplicitProducerKVP* entries;
    ImplicitProducerHash* prev;
  };

  inline void populate_initial_implicit_producer_hash() {
    implicitProducerHashCount.store(0, std::memory_order_relaxed);
    auto hash = &initialImplicitProducerHash;
    hash->capacity = INITIAL_IMPLICIT_PRODUCER_HASH_SIZE;
    hash->entries = &initialImplicitProducerHashEntries[0];
    for (size_t i = 0; i != INITIAL_IMPLICIT_PRODUCER_HASH_SIZE; ++i) {
      initialImplicitProducerHashEntries[i].key.store(
        details::invalid_thread_id, std::memory_order_relaxed
      );
    }
    hash->prev = nullptr;
    implicitProducerHash.store(hash, std::memory_order_relaxed);
  }

  ImplicitProducer* get_or_add_implicit_producer() {
    // Note that since the data is essentially thread-local (key is thread ID),
    // there's a reduced need for fences (memory ordering is already consistent
    // for any individual thread), except for the current table itself.

    // Start by looking for the thread ID in the current and all previous hash
    // tables. If it's not found, it must not be in there yet, since this same
    // thread would have added it previously to one of the tables that we
    // traversed.

    // Code and algorithm adapted from
    // http://preshing.com/20130605/the-worlds-simplest-lock-free-hash-table

#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODHASH
    debug::DebugLock lock(implicitProdMutex);
#endif

    auto id = details::thread_id();
    auto hashedId = details::hash_thread_id(id);

    auto mainHash = implicitProducerHash.load(std::memory_order_acquire);
    assert(
      mainHash != nullptr
    ); // silence clang-tidy and MSVC warnings (hash cannot be null)
    for (auto hash = mainHash; hash != nullptr; hash = hash->prev) {
      // Look for the id in this hash
      auto index = hashedId;
      while (true) { // Not an infinite loop because at least one slot is free
                     // in the hash table
        index &= hash->capacity - 1u;

        auto probedKey =
          hash->entries[index].key.load(std::memory_order_relaxed);
        if (probedKey == id) {
          // Found it! If we had to search several hashes deep, though, we
          // should lazily add it to the current main hash table to avoid the
          // extended search next time. Note there's guaranteed to be room in
          // the current hash table since every subsequent table implicitly
          // reserves space for all previous tables (there's only one
          // implicitProducerHashCount).
          auto value = hash->entries[index].value;
          if (hash != mainHash) {
            index = hashedId;
            while (true) {
              index &= mainHash->capacity - 1u;
              auto empty = details::invalid_thread_id;
              auto reusable = details::invalid_thread_id2;
              if (mainHash->entries[index].key.compare_exchange_strong(
                    empty, id, std::memory_order_seq_cst,
                    std::memory_order_relaxed
                  ) ||
                  mainHash->entries[index].key.compare_exchange_strong(
                    reusable, id, std::memory_order_seq_cst,
                    std::memory_order_relaxed
                  )) {
                mainHash->entries[index].value = value;
                break;
              }
              ++index;
            }
          }

          return value;
        }
        if (probedKey == details::invalid_thread_id) {
          break; // Not in this hash table
        }
        ++index;
      }
    }

    // Insert!
    auto newCount =
      1 + implicitProducerHashCount.fetch_add(1, std::memory_order_relaxed);
    while (true) {
      // NOLINTNEXTLINE(clang-analyzer-core.NullDereference)
      if (newCount >= (mainHash->capacity >> 1) &&
          !implicitProducerHashResizeInProgress.test_and_set(
            std::memory_order_acquire
          )) {
        // We've acquired the resize lock, try to allocate a bigger hash table.
        // Note the acquire fence synchronizes with the release fence at the end
        // of this block, and hence when we reload implicitProducerHash it must
        // be the most recent version (it only gets changed within this locked
        // block).
        mainHash = implicitProducerHash.load(std::memory_order_acquire);
        if (newCount >= (mainHash->capacity >> 1)) {
          size_t newCapacity = mainHash->capacity << 1;
          while (newCount >= (newCapacity >> 1)) {
            newCapacity <<= 1;
          }
          auto raw = Traits::malloc(
            sizeof(ImplicitProducerHash) +
            std::alignment_of<ImplicitProducerKVP>::value - 1 +
            sizeof(ImplicitProducerKVP) * newCapacity
          );

          auto newHash = new (raw) ImplicitProducerHash;
          newHash->capacity = static_cast<size_t>(newCapacity);
          newHash->entries = reinterpret_cast<ImplicitProducerKVP*>(
            details::align_for<ImplicitProducerKVP>(
              raw + sizeof(ImplicitProducerHash)
            )
          );
          for (size_t i = 0; i != newCapacity; ++i) {
            new (newHash->entries + i) ImplicitProducerKVP;
            newHash->entries[i].key.store(
              details::invalid_thread_id, std::memory_order_relaxed
            );
          }
          newHash->prev = mainHash;
          implicitProducerHash.store(newHash, std::memory_order_release);
          implicitProducerHashResizeInProgress.clear(std::memory_order_release);
          mainHash = newHash;
        } else {
          implicitProducerHashResizeInProgress.clear(std::memory_order_release);
        }
      }

      // If it's < three-quarters full, add to the old one anyway so that we
      // don't have to wait for the next table to finish being allocated by
      // another thread (and if we just finished allocating above, the condition
      // will always be true)
      if (newCount < (mainHash->capacity >> 1) + (mainHash->capacity >> 2)) {
        auto producer =
          static_cast<ImplicitProducer*>(recycle_or_create_producer());

        producer->threadExitListener.callback =
          &ConcurrentQueue::implicit_producer_thread_exited_callback;
        producer->threadExitListener.userData = producer;
        details::ThreadExitNotifier::subscribe(&producer->threadExitListener);

        auto index = hashedId;
        while (true) {
          index &= mainHash->capacity - 1u;
          auto empty = details::invalid_thread_id;
          auto reusable = details::invalid_thread_id2;
          if (mainHash->entries[index].key.compare_exchange_strong(
                reusable, id, std::memory_order_seq_cst,
                std::memory_order_relaxed
              )) {
            implicitProducerHashCount.fetch_sub(
              1, std::memory_order_relaxed
            ); // already counted as a used slot
            mainHash->entries[index].value = producer;
            break;
          }
          if (mainHash->entries[index].key.compare_exchange_strong(
                empty, id, std::memory_order_seq_cst, std::memory_order_relaxed
              )) {
            mainHash->entries[index].value = producer;
            break;
          }
          ++index;
        }
        return producer;
      }

      // Hmm, the old hash is quite full and somebody else is busy allocating a
      // new one. We need to wait for the allocating thread to finish (if it
      // succeeds, we add, if not, we try to allocate ourselves).
      mainHash = implicitProducerHash.load(std::memory_order_acquire);
    }
  }

  void implicit_producer_thread_exited(ImplicitProducer* producer) {
    // Remove from hash
#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODHASH
    debug::DebugLock lock(implicitProdMutex);
#endif
    auto hash = implicitProducerHash.load(std::memory_order_acquire);
    assert(hash != nullptr); // The thread exit listener is only registered if
                             // we were added to a hash in the first place
    auto id = details::thread_id();
    auto hashedId = details::hash_thread_id(id);
    details::thread_id_t probedKey;

    // We need to traverse all the hashes just in case other threads aren't on
    // the current one yet and are trying to add an entry thinking there's a
    // free slot (because they reused a producer)
    for (; hash != nullptr; hash = hash->prev) {
      auto index = hashedId;
      do {
        index &= hash->capacity - 1u;
        probedKey = id;
        if (hash->entries[index].key.compare_exchange_strong(
              probedKey, details::invalid_thread_id2, std::memory_order_seq_cst,
              std::memory_order_relaxed
            )) {
          break;
        }
        ++index;
      } while (probedKey !=
               details::invalid_thread_id); // Can happen if the hash has
                                            // changed but we weren't put back
                                            // in it yet, or if we weren't added
                                            // to this hash in the first place
    }

    // Mark the queue as being recyclable
    producer->inactive.store(true, std::memory_order_release);
  }

  static void implicit_producer_thread_exited_callback(void* userData) {
    auto producer = static_cast<ImplicitProducer*>(userData);
    auto queue = producer->parent;
    queue->implicit_producer_thread_exited(producer);
  }

private:
  std::atomic<ImplicitProducer*> producerListTail;
  std::atomic<std::uint32_t> producerCount;

  std::atomic<size_t> initialBlockPoolIndex;
  Block* initialBlockPool;
  size_t initialBlockPoolSize;

#ifndef MCDBGQ_USEDEBUGFREELIST
  FreeList<Block> freeList;
#else
  debug::DebugFreeList<Block> freeList;
#endif

  std::atomic<ImplicitProducerHash*> implicitProducerHash;
  std::atomic<size_t>
    implicitProducerHashCount; // Number of slots logically used
  ImplicitProducerHash initialImplicitProducerHash;
  std::array<ImplicitProducerKVP, INITIAL_IMPLICIT_PRODUCER_HASH_SIZE>
    initialImplicitProducerHashEntries;
  std::atomic_flag implicitProducerHashResizeInProgress;

  std::atomic<std::uint32_t> nextExplicitConsumerId;
  std::atomic<std::uint32_t> globalExplicitConsumerOffset;

#ifdef MCDBGQ_NOLOCKFREE_IMPLICITPRODHASH
  debug::DebugMutex implicitProdMutex;
#endif

#ifdef TMC_MOODYCAMEL_QUEUE_INTERNAL_DEBUG
  std::atomic<ExplicitProducer*> explicitProducers;
  std::atomic<ImplicitProducer*> implicitProducers;
#endif
};

} // namespace tmc::queue

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#if defined(__GNUC__) && !defined(__INTEL_COMPILER)
#pragma GCC diagnostic pop
#endif
