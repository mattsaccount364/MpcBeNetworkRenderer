#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>
#include <unistd.h>

namespace {
std::atomic<std::uint64_t> count{};
std::atomic<int> *phase{};
thread_local bool resolving{};
alignas(64) std::byte bootstrap[65536];
std::atomic<std::size_t> bootstrap_used{};
void *
emergency(std::size_t n)
{
    const auto at = bootstrap_used.fetch_add((n + 63) & ~std::size_t(63));
    if (at + n > sizeof(bootstrap))
        _exit(125);
    return bootstrap + at;
}
bool
temporary(void *p)
{
    return p >= static_cast<void *>(bootstrap) && p < static_cast<void *>(bootstrap + sizeof(bootstrap));
}
template <class F>
F
resolve(const char *name)
{
    resolving = true;
    auto f = reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
    resolving = false;
    return f;
}
void
event()
{
    if (phase && phase->load(std::memory_order_relaxed))
        count.fetch_add(1, std::memory_order_relaxed);
}
__attribute__((constructor)) void
init()
{
    phase = static_cast<std::atomic<int> *>(dlsym(RTLD_DEFAULT, "netaudio_playing"));
}
} // namespace
extern "C" std::uint64_t
netaudio_allocation_count()
{
    return count.load();
}
extern "C" bool
netaudio_guard_active()
{
    return phase != nullptr;
}
extern "C" void *
malloc(std::size_t n)
{
    if (resolving)
        return emergency(n);
    static auto real = resolve<void *(*)(std::size_t)>("malloc");
    event();
    return real(n);
}
extern "C" void *
calloc(std::size_t n, std::size_t size)
{
    if (resolving)
        return emergency(n * size);
    static auto real = resolve<void *(*)(std::size_t, std::size_t)>("calloc");
    event();
    return real(n, size);
}
extern "C" void *
realloc(void *p, std::size_t n)
{
    if (resolving || temporary(p))
        return emergency(n);
    static auto real = resolve<void *(*)(void *, std::size_t)>("realloc");
    event();
    return real(p, n);
}
extern "C" void
free(void *p)
{
    if (!p || temporary(p))
        return;
    static auto real = resolve<void (*)(void *)>("free");
    event();
    real(p);
}
extern "C" int
posix_memalign(void **p, std::size_t alignment, std::size_t size)
{
    static auto real = resolve<int (*)(void **, std::size_t, std::size_t)>("posix_memalign");
    event();
    return real(p, alignment, size);
}
extern "C" void *
aligned_alloc(std::size_t alignment, std::size_t size)
{
    static auto real = resolve<void *(*)(std::size_t, std::size_t)>("aligned_alloc");
    event();
    return real(alignment, size);
}
