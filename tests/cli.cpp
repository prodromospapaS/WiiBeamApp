// Runs the converter on a PC: cli DISC BASE OUTPUT WII_COMMON WIIU_COMMON MODE TITLE [STOP_AT_PERCENT]
#include "../source/convert.h"
#include "../source/disc.h"
#include "../source/error.h"
#include <cstdio>
#include <cstdlib>

static Key key(const char *hex) {
    Key k{};
    for (int i = 0; i < 16; i++) {
        unsigned v = 0;
        sscanf(hex + i * 2, "%2x", &v);
        k[i] = (uint8_t) v;
    }
    return k;
}

int main(int argc, char **argv) {
    if (argc < 8) return 2;
    Conversion c;
    c.disc = argv[1];
    c.base = argv[2];
    c.output = argv[3];
    c.wiiCommon = key(argv[4]);
    c.wiiuCommon = key(argv[5]);
    c.mode = argv[6];
    c.title = argv[7];
    c.artwork = {{"iconTex.tga", "icon"}};
    const int stop = argc > 8 ? atoi(argv[8]) : 101;
    uint64_t planned = 0, last = 0;
    c.planned = [&](uint64_t n) { planned = n; };
    c.progress = [&](uint64_t done, uint64_t total) {
        if (done < last || done > total) {
            printf("progress went wrong\n");
            exit(3);
        }
        last = done;
        return done * 100 / total < (uint64_t) stop;
    };
    try {
        const DiscInfo d = readDiscInfo(c.disc);
        convert(c);
        printf("%s|%s|%llu\n", d.id.c_str(), d.title.c_str(), (unsigned long long) planned);
    } catch (const Stopped &) {
        printf("stopped\n");
        return 4;
    } catch (const std::exception &e) {
        printf("error: %s\n", e.what());
        return 1;
    }
}
