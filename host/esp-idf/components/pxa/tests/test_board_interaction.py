#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute actual BSP registration/viewport bodies with inert IDF/LVGL handles.

This is an offline source integration test, not a firmware or hardware run.
The actual C serializer and pinned rotation helper produce the tested JSON.
"""
from pathlib import Path
import argparse,hashlib,json,os,re,subprocess,sys,tempfile
from datetime import datetime
ROOT=Path(__file__).resolve().parents[5]
sys.path.insert(0,str(ROOT/'deps/pxa-system/tools/package'))
from interaction_contract import validate_device,evaluate

CAMERA={'schema':'pxa-app-interaction-1','profiles':[{'id':'touch','kind':'touch','complete':True,
    'requires':{'tap':'tap'},'contacts':1,'min_width':240,'min_height':200}]}

def body(source,signature):
    assert source.count(signature)==1,signature
    start=source.index(signature);first=source.index('{',start);depth=0
    # These bounded methods contain no braces in string/comment literals.
    for end in range(first,len(source)):
        if source[end]=='{':depth+=1
        elif source[end]=='}':
            depth-=1
            if not depth:return source[start:end+1]
    raise AssertionError('Unclosed production method')

PREFIX=r'''
#include "pxa/pxa_host_interaction.h"
#include "pxa/display_rotation.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
struct esp_app_desc_t { char project_name[32], version[32]; uint8_t app_elf_sha256[32]; };
static esp_app_desc_t image{};
static bool no_image;
static const esp_app_desc_t *esp_app_get_description() { return no_image ? nullptr : &image; }
struct ObservedRotation {
    uint8_t value=0; mutable unsigned reads=0;
    uint8_t load() const { ++reads; return value; }
};
'''

PANELS = {"ST7102": (480, 854), "JD9165T": (1024, 600), "JD9365DA-H3": (800, 1280),
          "RX050T-079-A01": (720, 1280), "RX101Q-078-A01": (800, 1280)}
GAMEPAD_CONTROLS = ["up", "down", "left", "right", "a", "b", "x", "y", "start", "select", "r"]
NO_TOUCH = {"failed-touch", "no-pointer0", "no-pointers", "slot0"}


def harness(board, registration, display, contacts, dimensions, support, gamepad):
    pai = board == 'pai-touch'
    cls = 'PaiTouchHardware' if pai else 'Board'
    pointers = 'physical_pointers_' if pai else 'pointers_'
    rotation = 'display_rotation_' if pai else 'rotation_'
    width, height = dimensions
    constants = (f'#define PAI_DISPLAY_WIDTH {width}\n#define PAI_DISPLAY_HEIGHT {height}\n' if pai
                 else f'struct PanelProfile {{ uint16_t width, height; }};\n'
                      f'static const PanelProfile panel{{{width}, {height}}};\n')
    definition = f'''class {cls} {{
public:
    bool touch_ready_ = true;
    unsigned touch_slots_ = {contacts};
    void* {pointers}[{contacts}]{{}};
    ObservedRotation {rotation};
    bool RegisterInteraction();
'''
    if pai:
        definition += 'void DisplaySize(uint16_t*, uint16_t*) const; };\n' + display + '\n'
    else:
        definition += 'const PanelProfile* panel_profile_ = &panel;\n' + display + '\n};\n'
    main=r'''
int main(int argc,char **argv) {
    assert(argc==2); std::string scenario=argv[1];
    std::strcpy(image.project_name,"test_firmware"); std::strcpy(image.version,"fixture-version");
    for(unsigned i=0;i<sizeof(image.app_elf_sha256);++i)image.app_elf_sha256[i]=i+1;
    BOARD board;
    for(auto &pointer:board.POINTERS)pointer=reinterpret_cast<void*>(uintptr_t(1));
    constexpr bool gamepad = HAS_GAMEPAD;
    bool expected=true;
    if(scenario=="failed-touch") {board.touch_ready_=false;expected=gamepad;}
    else if(scenario=="no-pointer0") {board.POINTERS[0]=nullptr;expected=gamepad;}
    else if(scenario=="no-pointers") {for(auto &pointer:board.POINTERS)pointer=nullptr;expected=gamepad;}
    else if(scenario=="gap") {board.POINTERS[1]=nullptr;}
    else if(scenario=="slot2") {board.touch_slots_=2;}
    else if(scenario=="slot0") {board.touch_slots_=0;expected=gamepad;}
    else if(scenario=="empty-project") {image.project_name[0]=0;expected=false;}
    else if(scenario=="empty-version") {image.version[0]=0;expected=false;}
    else if(scenario=="unterminated-project") {std::memset(image.project_name,'x',sizeof(image.project_name));expected=false;}
    else if(scenario=="unterminated-version") {std::memset(image.version,'x',sizeof(image.version));expected=false;}
    else if(scenario=="zero-elf") {std::memset(image.app_elf_sha256,0,sizeof(image.app_elf_sha256));expected=false;}
    else if(scenario=="ff-elf") {std::memset(image.app_elf_sha256,255,sizeof(image.app_elf_sha256));expected=false;}
    else if(scenario=="no-image") {no_image=true;expected=false;}
    else assert(scenario=="healthy");
    assert(board.RegisterInteraction()==expected);
    char output[PXA_INTERACTION_MAX_BYTES+1];size_t size=999;
    if(!expected) {
        std::memset(output,0xa5,sizeof(output));
        assert(!pxa_host_interaction_describe(output,sizeof(output),&size));assert(size==0 && !output[0]);
        puts("unreported");return 0;
    }
    for(unsigned rotation=0;rotation<4;++rotation) {
        board.ROTATION.value=rotation;unsigned reads=board.ROTATION.reads;
        assert(pxa_host_interaction_describe(output,sizeof(output),&size));
        assert(size==std::strlen(output) && board.ROTATION.reads==reads+1);
        puts(output);
    }
    // The registry borrows the published descriptor. A rejected registration
    // must leave the previous snapshot intact, including its contact count.
    const std::string previous = output;
    board.POINTERS[1]=nullptr;
    assert(!board.RegisterInteraction());
    assert(pxa_host_interaction_describe(output,sizeof(output),&size));
    assert(output == previous);
    puts(output);
}
'''
    for before, after in [('BOARD', cls), ('POINTERS', pointers), ('ROTATION', rotation),
                          ('HAS_GAMEPAD', str(gamepad).lower())]:
        main = main.replace(before, after)
    implementation = constants + definition + registration + '\n'
    if not pai:
        implementation = 'namespace espp4_a {\n' + implementation + '}\nusing espp4_a::Board;\n'
    return PREFIX + support + implementation + main


def gamepad_description(path):
    source = path.read_text()
    buttons = re.search(r'constexpr auto kButtons = .*?\n\}\);', source, re.S)[0]
    gpio_pins = sorted(set(re.findall(r'GPIO_NUM_\d+', buttons)))
    return ('#include "doit_rt_pxa_input.h"\n#include "pxa/ui.h"\n'
            'using gpio_num_t = int;\n'
            + 'enum { ' + ', '.join(gpio_pins) + ' };\n'
            + body(source, 'struct Button {') + ';\n' + buttons + '\n'
            + body(source, 'void DoitRtPxaInput::Describe(') + '\n')


def check_document(device, board, expected_contacts, dimensions, rotation):
    gamepad = board == 'doit-rt-pxa'
    assert device['physical']['max_contacts'] == expected_contacts
    assert device['physical']['touch'] is (True if expected_contacts is not None else None)
    assert device['physical']['simultaneous'] is None
    identity = device['identity']
    assert (identity['vendor'], identity['hardware_revision']) == (
        ('DOIT', '1.0') if gamepad else ('unknown', 'unknown'))
    assert identity['model'] == board
    suffix = 'inputs' if gamepad else 'touch'
    assert device['profile'] == {'id': f'pxa.reference.{board}.{suffix}', 'revision': 1}
    assert device['display']['shape'] == ('rounded' if board == 'pai-touch' else 'rectangle')
    assert identity['firmware_id'] == 'test_firmware'
    assert identity['firmware_version'] == 'fixture-version'
    assert identity['build_id'] == bytes(range(1, 33)).hex()

    controls = GAMEPAD_CONTROLS.copy() if gamepad else []
    modes = {mode['id']: mode for mode in device['modes']}
    if gamepad:
        controller = modes.pop('controller')
        assert controller['kind'] == 'controller'
        assert controller['actions'] == {
            control: {'control': control, 'events': ['press', 'release', 'hold'],
                      'hold_limit_ms': None, 'tap_latency_ms': None}
            for control in GAMEPAD_CONTROLS
        }
    if expected_contacts is not None:
        controls.append('touchscreen')
        touch = modes.pop('touch')
        assert touch['kind'] == 'touch'
        assert touch['actions'] == {'tap': {'control': 'touchscreen', 'events': ['tap'],
                                           'hold_limit_ms': 0, 'tap_latency_ms': None}}
    assert not modes
    assert [control['id'] for control in device['physical']['controls']] == controls
    expected = dimensions[::-1] if rotation & 1 else dimensions
    assert (device['display']['width'], device['display']['height']) == expected


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--camera-package',type=Path);args=parser.parse_args()
    camera=json.loads(args.camera_package.read_text())['interaction'] if args.camera_package else CAMERA
    assert camera==CAMERA,'Keep this explicit Camera compatibility requirement source-bound'
    requested=os.environ.get('PXA_TEST_ARTIFACTS')
    artifacts=Path(requested) if requested else ROOT/'local/artifacts/board-interaction'/datetime.now().strftime('%Y%m%d-%H%M%S')
    artifacts.mkdir(parents=True,exist_ok=bool(requested));runs=[];bindings=[]
    with tempfile.TemporaryDirectory(prefix='board-registry-',dir=artifacts) as directory:
        work=Path(directory);obj=work/'registry.o'
        common=['-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-omit-frame-pointer']
        subprocess.run([os.environ.get('CC','cc'),'-std=c99',*common,'-I'+str(ROOT/'host/esp-idf/components/pxa/include'),
            '-c',str(ROOT/'host/esp-idf/components/pxa/src/runtime/pxa_host_interaction.c'),'-o',str(obj)],check=True)
        boards = ROOT / 'firmware/boards'
        p4 = boards / 'espp4-a'
        panel_path = p4 / 'src/panel.c'
        profiles = {
            name: (int(width), int(height))
            for name, width, height in re.findall(
                r'\.profile = \{\s*\.name = "([^"]+)".*?\.width = (\d+), \.height = (\d+)',
                panel_path.read_text(), re.S)
        }
        assert profiles == PANELS

        for board in ['pai-touch', 'espp4-a', 'doit-rt-pxa']:
            pai = board == 'pai-touch'
            gamepad = board == 'doit-rt-pxa'
            support = ''
            if pai:
                path = boards / board / 'src/pai_touch_hardware.cc'
                source = path.read_text()
                registration = body(source, 'bool PaiTouchHardware::RegisterInteraction() {')
                display = body(source, 'void PaiTouchHardware::DisplaySize(')
                config = (boards / board / 'include/pai_touch_config.h').read_text()
                dimensions = tuple(int(re.search(rf'#define PAI_DISPLAY_{axis} (\d+)', config)[1])
                                   for axis in ('WIDTH', 'HEIGHT'))
                header = (boards / board / 'include/pai_touch_hardware.h').read_text()
                contacts = int(re.search(r'kTouchMaxPointers = (\d+)', header)[1])
                assert (*dimensions, contacts) == (296, 240, 2)
                assert 'touch_ready_ = InitializeTouch();' in source
                assert 'if (touch_ready_ && !RegisterInteraction())' in source
                panels = {'built-in': dimensions}
            else:
                path = p4 / 'src/input.cc'
                source = path.read_text()
                registration = body(source, 'bool Board::RegisterInteraction() {')
                header = (p4 / 'src/board.h').read_text()
                display = '\n'.join(body(header, signature) for signature in
                                    ('void DisplaySize(', 'uint16_t Width() const {', 'uint16_t Height() const {'))
                touch = (p4 / 'include/espp4_a_touch.h').read_text()
                contacts = int(re.search(r'kTouchPointers = (\d+)', touch)[1])
                assert contacts == 5
                assert 'touch_ready_ = OpenTouchBus() && Touch();' in source
                startup = (p4 / 'src/board.cc').read_text()
                assert 'if ((touch_ready_ || Carrier::kHasGamepad) && !RegisterInteraction())' in startup
                carrier_dir = boards / board / ('include' if gamepad else 'src/carrier')
                carrier = (carrier_dir / 'espp4_carrier.h').read_text()
                pins = (carrier_dir / 'espp4_pins.h').read_text()
                model = re.search(r'^#define PXA_ESPP4_MODEL "[^"]+"$', pins, re.M)[0]
                has_gamepad = re.search(r'static constexpr bool kHasGamepad = (?:true|false);', carrier)[0]
                if gamepad:
                    support = gamepad_description(boards / board / 'src/doit_rt_pxa_input.cc')
                support += (model + '\nnamespace espp4_a { struct Carrier {\n' + has_gamepad + '\n'
                            + body(carrier, 'static void Describe(') + '\n}; }\n')
                # The RT-PXA carrier uses the fixed ST7102 panel.
                panels = {'ST7102': profiles['ST7102']} if gamepad else profiles

            scenarios = ['healthy', 'gap', 'failed-touch', 'no-pointer0', 'no-pointers',
                         'empty-project', 'empty-version', 'unterminated-project',
                         'unterminated-version', 'zero-elf', 'ff-elf', 'no-image']
            if not pai:
                scenarios += ['slot2', 'slot0']
            for panel, dimensions in panels.items():
                name = f'{board}-{panel}'
                cpp = work / f'{name}.cc'
                cpp.write_text(harness(board, registration, display, contacts, dimensions, support, gamepad))
                exe = work / name
                command = [os.environ.get('CXX', 'c++'), '-std=c++20', *common,
                           '-Wno-missing-field-initializers', '-no-pie',
                           '-I' + str(ROOT / 'host/esp-idf/components/pxa/include'),
                           '-I' + str(ROOT / 'deps/pxa-system/libpxa/include'),
                           '-I' + str(boards / 'doit-rt-pxa/include'), str(cpp), str(obj), '-o', str(exe)]
                subprocess.run(command, check=True)
                bindings.append({'board': board, 'panel': panel,
                                 'production_source_sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                                 'registration_body_sha256': hashlib.sha256(registration.encode()).hexdigest(),
                                 'viewport_body_sha256': hashlib.sha256(display.encode()).hexdigest(),
                                 'support_sha256': hashlib.sha256(support.encode()).hexdigest(),
                                 'compiler_command': command})
                for scenario in scenarios:
                    result = subprocess.run([str(exe), scenario], capture_output=True, text=True)
                    assert result.returncode == 0, f'{name} {scenario}: {result.stderr}'
                    if result.stdout.strip() == 'unreported':
                        assert evaluate(camera, None)['status'] == 'unknown'
                        runs.append({'board': board, 'panel': panel, 'scenario': scenario,
                                     'descriptor': None, 'Camera_status': 'unknown'})
                        continue
                    documents = [validate_device(json.loads(line)) for line in result.stdout.splitlines()]
                    assert len(documents) == 5
                    expected_contacts = {'gap': 1, 'slot2': 2}.get(scenario, contacts)
                    if scenario in NO_TOUCH:
                        assert gamepad
                        expected_contacts = None
                    camera_status = 'incompatible' if expected_contacts is None else 'compatible'
                    for index, device in enumerate(documents):
                        check_document(device, board, expected_contacts, dimensions, min(index, 3))
                        evaluation = evaluate(camera, device)
                        assert evaluation['status'] == camera_status and evaluation['verified'] is False
                    runs.append({'board': board, 'panel': panel, 'scenario': scenario,
                                 'snapshots': len(documents), 'actual_contacts': expected_contacts,
                                 'Camera_status': camera_status, 'hardware_verified': False})
    report={'passed':True,'scope':'Actual BSP registration+DisplaySize function bodies with inert hardware handles + actual C registry + pinned SDK contract; no fullfirmwarebuild/physicaldevice',
        'source_bindings':bindings,'runs':runs,'compiler':subprocess.check_output([os.environ.get('CXX','c++'),'--version'],text=True).splitlines()[0]}
    (artifacts/'board-interaction-results.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print('Board interaction passed for Pai Touch, five ESPP4-A panels and RT-PXA with or without touch')

if __name__=='__main__':main()
