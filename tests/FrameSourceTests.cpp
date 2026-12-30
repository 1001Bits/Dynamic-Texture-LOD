#include "../src/FrameSource.h"

#include <cstdio>

namespace
{
    int g_failures = 0;

    void Check(bool a_ok, const char* a_what)
    {
        if (!a_ok) {
            std::printf("FAILED: %s\n", a_what);
            ++g_failures;
        }
    }

    int renderer = 0, real = 0, other = 0;  // only their addresses matter
}

int main()
{
    {
        FrameSource source;
        source.Start(1000);
        Check(source.IsFrame(&renderer, &renderer, 1000), "the renderer's swap chain is a frame");
        Check(!source.IsFrame(&other, &renderer, 1500), "another swap chain is no frame while the renderer's presents");
        Check(source.IsFrame(&renderer, &renderer, 1900), "the renderer's swap chain still is");
        Check(!source.IsFrame(&other, &renderer, 2899), "another swap chain is no frame just under a second after one");
        Check(source.StandIn() == nullptr, "nothing stands in while frames arrive");
    }
    {
        // ReShade: the renderer's swap chain never reaches the hook, the real one presents for it.
        FrameSource source;
        source.Start(1000);
        Check(!source.IsFrame(&real, &renderer, 1100), "no stand-in in the first second");
        Check(source.IsFrame(&real, &renderer, 2000), "a second of silence: the swap chain presenting stands in");
        Check(source.StandIn() == &real, "it is remembered");
        Check(source.IsFrame(&real, &renderer, 2016), "every later call of it is a frame");
        Check(!source.IsFrame(&other, &renderer, 2020), "a third swap chain is no frame while the stand-in presents");
    }
    {
        // The stand-in gives way as soon as the renderer's swap chain reaches the hook.
        FrameSource source;
        source.Start(0);
        Check(source.IsFrame(&real, &renderer, 5000), "stands in");
        Check(source.IsFrame(&renderer, &renderer, 5016), "the renderer's swap chain is back");
        Check(source.StandIn() == nullptr, "the stand-in is dropped");
        Check(!source.IsFrame(&real, &renderer, 5032), "the old stand-in is no frame any more");
    }
    {
        // A stand-in that stops is replaced after the same silence.
        FrameSource source;
        source.Start(0);
        Check(source.IsFrame(&real, &renderer, 2000), "stands in");
        Check(!source.IsFrame(&other, &renderer, 2500), "the other swap chain waits");
        Check(source.IsFrame(&other, &renderer, 3000), "and takes over after a second without a frame");
        Check(source.StandIn() == &other, "it is remembered");
    }
    {
        // The renderer's swap chain is unreadable: nothing is a frame until the silence ends.
        FrameSource source;
        source.Start(1000);
        Check(!source.IsFrame(&real, nullptr, 1500), "no renderer swap chain, no frame yet");
    }
    {
        // Concurrent Present with an older timestamp must not underflow and hijack stand-in.
        FrameSource source;
        source.Start(1000);
        Check(source.IsFrame(&renderer, &renderer, 2000), "renderer advances lastFrame to 2000");
        Check(!source.IsFrame(&other, &renderer, 1990), "older timestamp from another swap chain must not hijack");
        Check(source.StandIn() == nullptr, "stand-in stays unset after older timestamp");
        Check(!source.IsFrame(&other, &renderer, 2000), "equal timestamp from another swap chain must not hijack");
    }
    if (g_failures) return 1;
    std::printf("FrameSource tests passed\n");
    return 0;
}
