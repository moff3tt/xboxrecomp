/* nv2a_tex_color_no_alpha: the texture formats with no alpha channel.
 *
 * JSRF's boost blur renders its scene into two targets and reads them back
 * as LIN_R5G6B5 (0x11). On the console that alpha is 1; the D3D11 back end
 * sampled its RGBA copy of the target instead, whose alpha is whatever the
 * scene's draws wrote there. */
#include <stdio.h>
#include "nv2a_backend.h"

static int fails;

static void expect(uint32_t fmt, int want, const char *name)
{
    int got = nv2a_tex_color_no_alpha(fmt);
    if (got != want) {
        printf("FAIL 0x%02X %s: no_alpha %d, want %d\n", (unsigned)fmt, name, got, want);
        fails++;
    }
}

int main(void)
{
    expect(0x03, 1, "X1R5G5B5");
    expect(0x05, 1, "R5G6B5");
    expect(0x07, 1, "X8R8G8B8");
    expect(0x1C, 1, "LIN_X1R5G5B5");
    expect(0x11, 1, "LIN_R5G6B5");
    expect(0x1E, 1, "LIN_X8R8G8B8");

    expect(0x02, 0, "A1R5G5B5");
    expect(0x04, 0, "A4R4G4B4");
    expect(0x06, 0, "A8R8G8B8");
    expect(0x0C, 0, "DXT1");
    expect(0x0E, 0, "DXT3");
    expect(0x0F, 0, "DXT5");
    expect(0x10, 0, "LIN_A1R5G5B5");
    expect(0x12, 0, "LIN_A8R8G8B8");
    expect(0x1D, 0, "LIN_A4R4G4B4");
    expect(0x19, 0, "A8");
    expect(0x1F, 0, "LIN_A8");

    if (fails)
        return 1;
    printf("nv2a-tex-alpha: ok\n");
    return 0;
}
