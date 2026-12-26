#include "waydisplay/wd_file.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            std::fprintf(stderr, "file transfer line %d: %s\n", __LINE__, #x);                                                             \
            std::exit(1);                                                                                                                  \
        }                                                                                                                                  \
    } while (0)
int main() {
    char dir[] = "/tmp/waydisplay-file-XXXXXX";
    CHECK(mkdtemp(dir));
    std::string source = std::string(dir) + "/source", dest = std::string(dir) + "/destination", partial = dest + ".waydisplay-part";
    std::string bytes(3 * WD_FILE_CHUNK + 57, 0);
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(i % 251);
    std::ofstream(source, std::ios::binary).write(bytes.data(), bytes.size());
    uint8_t a[sizeof(wd_file_header) + WD_FILE_CHUNK], b[sizeof(a)];
    for (unsigned round = 0; round < 2; ++round)
    {
        auto* tx = wd_file_open(source.c_str(), true);
        auto* rx = wd_file_open(dest.c_str(), false);
        CHECK(tx && rx);
        auto n = wd_file_step(rx, 1, 2, nullptr, 0, b);
        for (unsigned i = 0; i < 8; ++i)
        {
            auto len = wd_file_step(tx, 1, 2, b, n, a);
            if (!len)
                break;
            CHECK(!wd_file_step(rx, 1, 3, a, len, b));
            n = wd_file_step(rx, 1, 2, a, len, b);
            wd_file_header h{};
            memcpy(&h, b, sizeof(h));
            CHECK(h.operation != WD_FILE_CANCEL);
            if (!i)
                CHECK(h.offset == round * WD_FILE_CHUNK);
            if (!round && i == 1)
                break;
        }
        wd_file_close(rx);
        wd_file_close(tx);
        if (!round)
            CHECK(access(dest.c_str(), F_OK) != 0 && access(partial.c_str(), F_OK) == 0);
    }
    CHECK(!wd_file_open(dest.c_str(), false));
    std::ifstream in(dest, std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == bytes);
    CHECK(access(partial.c_str(), F_OK) != 0);
    CHECK(unlink(dest.c_str()) == 0 && !symlink(source.c_str(), partial.c_str()));
    CHECK(!wd_file_open(dest.c_str(), false));
    CHECK(!unlink(partial.c_str()) && !unlink(source.c_str()) && !rmdir(dir));
}
