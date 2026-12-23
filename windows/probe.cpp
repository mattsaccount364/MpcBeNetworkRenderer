#include "client.hpp"
#include <cstdio>
#include <cstdlib>
using namespace netaudio;
using namespace netaudio::win;
int
wmain(int argc, wchar_t **argv)
{
    Settings s;
    if (argc > 1)
        wcsncpy_s(s.host, argv[1], _TRUNCATE);
    if (argc > 2)
        s.port = static_cast<std::uint16_t>(_wtoi(argv[2]));
    s.verification = argc > 3 && wcscmp(argv[3], L"verify") == 0;
    Client client(s);
    Format f;
    auto e = client.configure(f);
    if (e != Error::ok) {
        std::fprintf(stderr, "Endpoint: %s\n", error_name(e));
        return 1;
    }
    const auto st = client.status();
    std::printf("Connected; backend=%s realtime=%llu locked=%llu capacity=%llu\n",
                s.verification ? "verification" : "HDMI",
                st.value[Stat::realtime_enabled],
                st.value[Stat::memory_locked],
                st.value[Stat::capacity_bytes]);
    client.stop();
    return 0;
}
