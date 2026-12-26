// LOCAL (PON): the text language. The title's set-up (0x156CF7) reads XGetLanguage and XGetGameRegion and honours the
// console language only on a European console (region 4); on this NTSC disc's region 1 it is always English. Its own
// language number goes to [0x2EF59C] and [0x2EF5A0]: 0 English, 1 French, 3 Spanish, 4 German, 5 Italian. Here the
// setting (app::g_xbox_language, an XC_LANGUAGE value) is put there after the original, whatever the region.
#include "app/app.h"
#include "core/log.h"
#include "xdk/hle.h"

namespace {
uint32_t TitleLanguage(uint32_t xc) {
    switch (xc) {
        case 3: return 4;  // German
        case 4: return 1;  // French
        case 5: return 3;  // Spanish
        case 6: return 5;  // Italian
        default: return 0; // English
    }
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00156CF7);
X86_FUNC(sub_00156CF7) {
    __imp__sub_00156CF7(ctx, base);
    const uint32_t was = kernel::R32(0x2EF59C), want = TitleLanguage(app::g_xbox_language);
    kernel::W32(0x2EF59C, want);
    kernel::W32(0x2EF5A0, want);
    static bool logged = false;
    if (!logged) LOGR("language: the title chose %u, set to %u (console language %u)", was, want, uint32_t(app::g_xbox_language));
    logged = true;
}
