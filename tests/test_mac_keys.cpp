#include "app/session/mac_keys.hpp"
#include "tests/check.hpp"

#include <set>
#include <utility>

using namespace macx;
using namespace macx::app;

int main() {
    // No position, and no PC key, appears twice.
    std::set<uint16_t> positions;
    std::set<std::pair<uint8_t, bool>> scanCodes;
    for (const MacKey& entry : kMacKeys) {
        CHECK(positions.insert(entry.keyCode).second);
        CHECK(scanCodes.insert({entry.key.scanCode, entry.key.extended}).second);
        CHECK(entry.key.virtualKey != 0 && entry.key.scanCode != 0);
        CHECK(entry.key.scanCode < 0x59);
    }
    for (int letter = 'A'; letter <= 'Z'; ++letter) {
        int count = 0;
        for (const MacKey& entry : kMacKeys) {
            count += entry.key.virtualKey == letter ? 1 : 0;
        }
        CHECK(count == 1);
    }
    CHECK(windowsKey(0x0D)->virtualKey == 'W' && windowsKey(0x0D)->scanCode == 0x11);
    CHECK(windowsKey(0x7E)->virtualKey == 0x26 && windowsKey(0x7E)->extended);
    CHECK(!windowsKey(0x37) && !windowsKey(0x36) && !windowsKey(0xFFFF)); // Command

    CHECK(isModifierDown(0x38, 0x20002) == true && isModifierDown(0x3C, 0x20002) == false);
    CHECK(isModifierDown(0x3E, 0x42000) == true && isModifierDown(0x3B, 0x42000) == false);
    CHECK(isModifierDown(0x3D, 0x80040) == true && isModifierDown(0x3A, 0x80040) == false);
    CHECK(!isModifierDown(kMacCapsLock, 0x10000) && !isModifierDown(0x00, 0));

    CHECK(windowsCharacter(u'a') == u'a' && windowsCharacter(0x7F) == 8);
    CHECK(windowsCharacter(0x03) == 13 && windowsCharacter(0xF700) == 0);
    return test::testResult();
}
