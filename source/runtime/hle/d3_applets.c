// Diablo III: the system library applets it can open (controller setup, user picker, error and web pages, eShop).
// On the Switch these launch a separate applet; our am service runs none, so the game's thread waited forever for
// one to finish (seen 2026-11-14: nn::hid::ShowControllerStrapGuide at boot). They are answered here at once:
// the controller setup counts as done, the user picker picks the one local user, and anything online is cancelled.
#include <string.h>

#include "../hle.h"
#include "../settings.h"
#include <stdbool.h>

extern const uint8_t g_user_id[16];  // runtime/services/acc.c

#define RESULT_CANCELLED ((10u << 9) | 128u)  // a library applet result for "closed without a choice"

HLE_FUNC("_ZN2nn3hid24ShowControllerStrapGuideEv", d3_show_strap_guide) {
    LOG("[applet] controller strap guide: skipped\n");
    c->x[0] = 0;
}

// nn::hid::ShowControllerSupport(const ControllerSupportArg &) -> Result: the controllers as they are are fine
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportERKNS0_20ControllerSupportArgE", d3_show_controller_support) {
    LOG("[applet] controller support: accepted\n");
    c->x[0] = 0;
}

// nn::account::ShowUserSelector(Uid *out, const UserSelectionSettings &) -> Result: the one local user
// (couch co-op, services/acc.c: the first of our users the game hasn't signed in yet - UserSelectionSettings begins with
// the list of 8 uids it must not offer; Video > Player > Players 2-4 save: player 1's user (old) or a guest instead)
HLE_FUNC("_ZN2nn7account16ShowUserSelectorEPNS0_3UidERKNS0_21UserSelectionSettingsE", d3_show_user_selector) {
    extern int acc_user_count(void);
    extern void acc_user_id_n(int n, uint8_t out[16]);
    uint8_t pick[16];
    memcpy(pick, g_user_id, 16);
    const uint8_t *invalid = (const uint8_t *)(uintptr_t)c->x[1];
    bool p1_taken = false;
    for (int k = 0; invalid && k < 8; k++) if (!memcmp(invalid + 16 * k, g_user_id, 16)) p1_taken = true;
    const char *what = "player 1's user";
    if (p1_taken && g_settings.d3_coop_saves == 2) {
        memset(pick, 0, 16);  // (an empty uid: the game makes the player a guest)
        what = "a guest (no saving)";
    } else if (p1_taken && acc_user_count() > 1) {
        for (int n = 1; n < acc_user_count(); n++) {
            uint8_t u[16];
            acc_user_id_n(n, u);
            bool taken = false;
            for (int k = 0; k < 8; k++) if (!memcmp(invalid + 16 * k, u, 16)) taken = true;
            if (!taken) { memcpy(pick, u, 16); what = n == 1 ? "player 2's own user" : n == 2 ? "player 3's own user" : "player 4's own user"; break; }
        }
    }
    if (c->x[0]) memcpy((void *)(uintptr_t)c->x[0], pick, 16);
    LOG("[applet] user selector: %s\n", what);
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn7account40ShowLicenseRequirementsForNetworkServiceERKNS0_10UserHandleE", d3_show_license) {
    LOG("[applet] network license requirements: cancelled (offline)\n");
    c->x[0] = RESULT_CANCELLED;
}

HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", d3_show_error) {
    LOG("[applet] error viewer: result 0x%x (not shown)\n", (uint32_t)c->x[0]);
}

// nn::web::ShowWebPage(WebPageReturnValue *, const ShowWebPageArg &) -> Result
HLE_FUNC("_ZN2nn3web11ShowWebPageEPNS0_18WebPageReturnValueERKNS0_14ShowWebPageArgE", d3_show_web_page) {
    LOG("[applet] web page: cancelled (offline)\n");
    c->x[0] = RESULT_CANCELLED;
}

HLE_FUNC("_ZN2nn7friends18ShowUserDetailInfoERKNS_7account3UidERKNS1_23NetworkServiceAccountIdERKNS0_15InAppScreenNameESA_",
         d3_show_user_detail) {
    LOG("[applet] friend profile: skipped (offline)\n");
}

HLE_FUNC("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE", d3_show_shop) {
    LOG("[applet] eShop add-on list: skipped (offline)\n");
}
