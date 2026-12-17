#include "doit_gamekit_2_input.h"
#include "doit_gamekit_2_recovery.h"
#include "doit_gamekit_2_refresh.h"
#include <cassert>
#include <cstdint>

using namespace doit_gamekit_2;

int main() {
    assert(!ControllerReportDue(0, true, 0, true, 249));
    assert(ControllerReportDue(0, true, 0, true, 250));
    assert(ControllerReportDue(1, true, 0, true, 0));
    assert(ControllerReportDue(0, true, 1, true, 0));
    assert(ControllerReportDue(0, false, 0, true, 0));
    assert(ControllerReportDue(0, true, 0, false, 0));
    assert(!ControllerReportDue(1, true, 1, true, 49));
    assert(ControllerReportDue(1, true, 1, true, 50));
    BoardUiQueue jobs;
    static int calls;
    auto count = [](void* arg) { ++*static_cast<int*>(arg); };
    for (unsigned i=0; i<16; ++i) assert(jobs.Post(count, &calls));
    assert(!jobs.Post(count, &calls));
    auto alarm = [] { calls += 100; };
    assert(jobs.Schedule(alarm, 20, 10));
    jobs.Drain(25);
    assert(calls==16);
    assert(jobs.Schedule(alarm, 26, 20));
    jobs.Drain(30);
    assert(calls==16);
    jobs.Drain(46);
    jobs.Drain(47);
    assert(calls==116);
    assert(jobs.Schedule(alarm, 47, 20));
    assert(jobs.Schedule(alarm, 48, 0));
    jobs.Drain(70);
    assert(calls==116);
    BoardDeadline input_timer, status_timer;
    assert(!input_timer.Remaining(1));
    input_timer.Arm(UINT32_MAX-2, 5);
    status_timer.Arm(UINT32_MAX-2, 1000);
    assert(input_timer.Remaining(1)==1 && !input_timer.Remaining(2));
    assert(status_timer.Remaining(2)==995);
    TouchRetry retry;
    assert(retry.healthy() && !retry.reset_low());
    assert(retry.Failed()==20 && !retry.healthy());
    retry.Succeeded();
    assert(retry.healthy() && retry.Failed()==20);
    assert(retry.Failed()==60 && !retry.reset_low());
    assert(retry.Failed()==20 && retry.reset_low());
    assert(retry.ReleaseReset()==300 && !retry.reset_low() && !retry.healthy());
    for (int n=0; n<300; ++n) assert(retry.Failed()==1000 && !retry.reset_low());
    retry.Succeeded();
    assert(retry.healthy());
    DirectUiPacing pacing;
    assert(!pacing.Quiet(0, false, false));
    assert(!pacing.Quiet(47, true, false));
    assert(pacing.Quiet(48, true, false));
    assert(!pacing.Quiet(49, true, true));
    assert(!pacing.Quiet(96, true, false));
    assert(pacing.Quiet(97, true, false));
    assert(!pacing.Quiet(98, false, false));
    RefreshTracker refresh;
    assert(refresh.pending());
    refresh.BeginRender();
    refresh.Invalidated();
    refresh.EndRender();
    assert(!refresh.pending());
    refresh.Invalidated();
    assert(refresh.pending());
    // A paused emulator hides its Surface but retains a root controller listener.
    assert(!NativeNavigation(false, false, true, false));
    assert(!NativeNavigation(false, false, true, true));
    assert(NativeNavigation(false, true, true, false)); // Permission / IME / recents.
    assert(NativeNavigation(false, true, true, true));
    assert(NativeNavigation(false, false, false, false)); // Native launcher.
    assert(!NativeNavigation(false, false, false, true)); // Legacy game Surface.
    assert(!NativeNavigation(true, true, true, false)); // Explicit cursor mode.
    // Simultaneous game and system keys debounce independently, including bit 13.
    Debouncer keys;
    assert(keys.Update(kButtonMask, 100) == 0);
    assert(keys.Update(kButtonMask, 111) == 0);
    assert(keys.Update(kButtonMask, 112) == kButtonMask);
    assert(keys.Update(A | Return, 113) == kButtonMask);
    assert(keys.Update(A | Return, 125) == (A | Return));
    assert(keys.Update(A, 126) == (A | Return));
    assert(keys.Update(A | Return, 127) == (A | Return));
    assert(keys.Update(A, 128) == (A | Return));
    assert(keys.Update(A, 140) == A);
    Debouncer wrapping;
    assert(wrapping.Update(Return, UINT32_MAX - 5) == 0);
    assert(wrapping.Update(Return, 6) == Return);
    assert(wrapping.Update(Return | (1u << 31), 7) == Return);

    Shortcuts lcd;
    (void)lcd.Update(Menu, 0, false);
    assert(!lcd.Update(Menu | Start, 20, false).recover_lcd);
    assert(!lcd.Update(Menu | Start, 1219, false).home);
    auto reset = lcd.Update(Menu | Start, 1220, false);
    assert(reset.recover_lcd && !reset.home && !reset.recents && !reset.buttons);
    assert(!lcd.Update(Menu | Start, 3100, false).recover_lcd);
    assert(!lcd.Update(Start, 3200, false).buttons);
    assert(!lcd.Update(0, 3300, false).recents);
    assert(lcd.Update(Start, 3310, false).buttons == Start);
    (void)lcd.Update(0, 3311);
    (void)lcd.Update(Menu | Start, 3500);
    assert(!lcd.Update(Menu, 3800).home);
    assert(!lcd.Update(0, 5200).recents);
    (void)lcd.Update(Menu | Start, UINT32_MAX - 399);
    assert(lcd.Update(Menu | Start, 800).recover_lcd);
    assert(!lcd.Update(0, 810).recents);

    PanelHealth health;
    assert(PanelHealth::Valid(0x9c, 0x05, 0, 0));
    assert(!PanelHealth::Valid(0x98, 0x05, 0, 0));
    assert(!PanelHealth::Valid(0x9c, 0x06, 0, 0));
    assert(!PanelHealth::Valid(0x9c, 0x05, 8, 0));
    for (unsigned i = 0; i < 100; ++i) assert(!health.Observe(false));
    assert(!health.Observe(true) && !health.armed());
    assert(!health.Observe(true) && health.armed());
    assert(!health.Observe(false) && !health.Observe(false));
    assert(!health.Observe(true));
    assert(!health.Observe(false) && !health.Observe(false) && health.Observe(false));
    assert(!health.armed());
    for (unsigned i = 0; i < 100; ++i) assert(!health.Observe(false));

    Shortcuts system;
    auto result = system.Update(Menu | Return | A, 100);
    assert(result.back && !result.home && !result.recents && result.buttons == 0);
    assert(!system.Update(Menu | Return | A, 200).back);
    result = system.Update(A, 300);
    assert(result.recents && !result.home && result.buttons == A);
    assert(!system.Update(A, 301).recents);
    assert(system.Update(Return, 302).back);
    (void)system.Update(0, 303);

    // A long MENU press emits Home once, with no trailing Recents on release.
    assert(!system.Update(Menu, 1000).home);
    assert(!system.Update(Menu, 1599).home);
    assert(system.Update(Menu, 1600).home);
    assert(!system.Update(Menu, 2000).home);
    assert(!system.Update(0, 2001).recents);
    (void)system.Update(Menu, UINT32_MAX - 299);
    assert(!system.Update(Menu, 299).home);
    assert(system.Update(Menu, 300).home);
    assert(!system.Update(0, 301).recents);

    // The existing SELECT shortcuts still consume their full press sequence.
    Shortcuts shortcuts;
    assert(shortcuts.Update(kControllerMask, 0).buttons == 0);
    (void)shortcuts.Update(0, 1);
    assert(shortcuts.Update(A | B | X | Y | L | R, 2).buttons == (A | B | X | Y | L | R));
    assert(!shortcuts.Update(Select | Start, 10).home);
    assert(!shortcuts.Update(Select | Start, 609).home);
    assert(shortcuts.Update(Select | Start, 610).home);
    assert(!shortcuts.Update(Select | Start, 900).home);
    assert(shortcuts.Update(Start, 901).buttons == 0);
    (void)shortcuts.Update(0, 902);
    assert(!shortcuts.Update(Select | X, 1000).toggle_pointer);
    assert(!shortcuts.Update(Select | X, 1001).toggle_pointer);
    assert(shortcuts.Update(X | A, 1002).buttons == (X | A));
    (void)shortcuts.Update(0, 1003);
    assert(shortcuts.Update(Select | L, 2000).volume_delta == -5);
    assert(shortcuts.Update(Select | L, 2249).volume_delta == 0);
    assert(shortcuts.Update(Select | L, 2250).volume_delta == -5);
    (void)shortcuts.Update(0, 2251);
    assert(shortcuts.Update(Select | R, 2300).volume_delta == 5);
    (void)shortcuts.Update(0, 2301);
    assert(!shortcuts.Update(Select | Y, 3000).provision_wifi);
    assert(!shortcuts.Update(Select | Y, 4199).provision_wifi);
    assert(shortcuts.Update(Select | Y, 4200).provision_wifi);
    assert(!shortcuts.Update(Select | Y, 4201).provision_wifi);
    (void)shortcuts.Update(0, 4202);
    assert(shortcuts.Update(Menu | Return, 4300).buttons == 0);

    Shortcuts game_keys;
    for (const uint32_t chord : {Select | Start, Select | L, Select | R, Select | X, Select | Y}) {
        auto action = game_keys.Update(chord, 0, false);
        assert(action.buttons == chord && !action.volume_delta && !action.home &&
               !action.toggle_pointer && !action.provision_wifi);
        action = game_keys.Update(chord, 5000, false);
        assert(action.buttons == chord && !action.home && !action.provision_wifi);
        (void)game_keys.Update(0, 5001, false);
    }
    auto volume = game_keys.Update(Menu | R, 6000, false);
    assert(volume.volume_delta == 5 && volume.buttons == 0 && !volume.recents);
    assert(!game_keys.Update(Menu | R, 6249, false).volume_delta);
    assert(game_keys.Update(Menu | R, 6250, false).volume_delta == 5);
    assert(!game_keys.Update(Menu | R, 7000, false).home);
    assert(!game_keys.Update(R, 7001, false).recents);
    assert(game_keys.Update(R, 7002, false).buttons == 0); // no trailing game R
    (void)game_keys.Update(0, 7003, false);
    volume = game_keys.Update(Menu | L, 7100, false);
    assert(volume.volume_delta == -5 && volume.buttons == 0);
    (void)game_keys.Update(0, 7101, false);
    assert(game_keys.Update(A | R, 7102, false).buttons == (A | R));
    auto mouse = game_keys.Update(Menu | X, 8000, false);
    assert(mouse.toggle_pointer && mouse.buttons == 0 && !mouse.recents);
    mouse = game_keys.Update(Menu | X, 9000, false);
    assert(!mouse.toggle_pointer && !mouse.home);
    assert(!game_keys.Update(X, 9001, false).recents);
    assert(game_keys.Update(X, 9002, false).buttons == 0);
    (void)game_keys.Update(0, 9003, false);
    assert(game_keys.Update(X, 9004, false).buttons == X);

    Shortcuts capture;
    assert(!capture.Update(Menu, 0, false).screenshot);
    const auto shot = capture.Update(Menu | Y, 30, false);
    assert(shot.screenshot && shot.buttons == 0 && !shot.home && !shot.recents);
    assert(!capture.Update(Menu | Y, 500, false).screenshot);
    assert(!capture.Update(Menu | Y | L, 650, false).volume_delta);
    assert(!capture.Update(Menu, 660, false).home);
    assert(!capture.Update(Menu | Y, 700, false).screenshot);
    assert(!capture.Update(Y, 701, false).recents);
    assert(capture.Update(Y, 702, false).buttons == 0);
    (void)capture.Update(0, 703, false);
    assert(capture.Update(Y, 710, false).buttons == Y);
    assert(!capture.Update(Menu | Y, 720, false).screenshot);
}
