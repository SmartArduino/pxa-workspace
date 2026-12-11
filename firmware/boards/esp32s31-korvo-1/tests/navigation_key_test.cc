#include "korvo_navigation_key.h"
#include <cassert>

int main() {
    using Action = KorvoNavigationAction;
    using Button = KorvoNavigationButton;
    KorvoNavigationKey key;
    key.press(0);
    assert(key.release(Button::Mode, 2000000) == Action::None);
    assert(!key.ready(false, 0));           // SET held during boot
    assert(!key.ready(false, 2000000));
    assert(!key.ready(true, 2010000));
    assert(!key.ready(false, 2060000));     // short idle gap
    assert(!key.ready(true, 2070000));
    assert(!key.ready(true, 2169999));
    assert(key.ready(true, 2170000));
    assert(key.ready(false, 2250000));      // normal press can reach the button driver
    assert(key.release(Button::Set, 2250000) == Action::None);
    key.press(2300000);
    assert(key.release(Button::Set, 2350000) == Action::Back);
    key.press(2400000);
    assert(key.release(Button::Set, 3100000) == Action::None);
    key.press(3150000);
    assert(key.release(Button::Mode, 3849999) == Action::Home);
    key.press(3900000);
    key.press(4400000); // A duplicate down must not restart the hold.
    assert(key.release(Button::Mode, 4600000) == Action::Recents);
    assert(key.release(Button::Mode, 4610000) == Action::None);
}
