#!/usr/bin/env python3
"""Exercise the real launch loader and parser, including ownership failures."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
ROOT=Path(__file__).resolve().parents[5]
SDK=ROOT/'deps/pxa-system'
sys.path.insert(0,str(ROOT/'host/esp-idf/components/pxa_product/tests'))
from test_startup import function
sys.path.insert(0,str(SDK/'tools/package'))
from build_package_manifest import main as build_manifest
parser=argparse.ArgumentParser();parser.add_argument('--libpxa',required=True);args=parser.parse_args()
component=ROOT/'host/esp-idf/components/pxa'
source=(component/'src/package/pxa_esp_package_store.c').read_text()
bodies='\n'.join(function(source[source.index("static size_t manifest_size_at_root("):],sig) for sig in (
    'static size_t manifest_stream_size(',
    'static int read_manifest_file(',
    'static int manifest_workspace_for_encoded(', 'static int load_manifest_file(',
    'static int manifest_matches_app_id(', 'static int manifest_publisher_root(', 'static bool card_variant_allowed(',
    'static bool card_launch_needs_verification(', 'static bool load_installed(', 'static bool prepare_manifest(',
    'pxa_status_t pxa_esp_package_store_begin_ime(', 'void pxa_esp_package_store_close_ime(',
    'bool pxa_esp_package_store_prepare_metadata(', 'bool pxa_esp_package_store_prepare_launch('))
host_source=(component/'src/runtime/pxa_esp_host.c').read_text()
bodies+='\n'+'\n'.join(function(host_source,sig) for sig in (
    'static bool copy_package_metadata_text(', 'static bool localize_manifest(',
    'bool pxa_esp_host_resolve_package_metadata('))
with tempfile.TemporaryDirectory(prefix='pxa-launch-') as temporary:
    temp=Path(temporary);package=temp/'package';(package/'artifacts').mkdir(parents=True)
    (package/'artifacts/main.esp32-s31.aot').write_bytes(b'opaque-aot-fixture')
    key=temp/'key.pem'
    subprocess.run(['openssl','genpkey','-algorithm','EC','-pkeyopt','ec_paramgen_curve:P-256','-out',str(key)],check=True,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
    public=subprocess.check_output(['openssl','pkey','-in',str(key),'-pubout','-outform','DER'])
    (temp/'publisher.bin').write_bytes(hashlib.sha256(public).digest())
    metadata=temp/'package.json';metadata.write_text(json.dumps({'format':'pxa-package-source-0.1','id':'launch-fixture','version':'1','name':'Launch fixture','components':[{'id':'main','kind':'ui','artifact':'aot','services':['log']}]}))
    build_manifest([str(metadata),str(package),str(key),'esp32-s31','fixture'])
    fixture=temp/'fixture.c';fixture.write_text((component/'tests/pxa_esp_launch_manifest_test.c').read_text().replace('// PRODUCTION',bodies))
    includes=[component/'src/package',component/'src/services',component/'include',SDK/'libpxa/include',SDK/'libpxa/adapters/include']
    flags=['-std=c99','-Wall','-Wextra','-Werror','-g']
    if os.environ.get('PXA_TEST_SANITIZERS')=='1':flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer']
    manifest=package/'manifest.pxm'
    signed=manifest.read_bytes()
    for enabled in (False, True):
        # ESP-IDF omits disabled bools from sdkconfig.h. The fixture corrupts
        # and removes the manifest, so restore the signed bytes for each run.
        manifest.write_bytes(signed)
        config=['-DCONFIG_PXA_VERIFY_SD_APP_ON_LAUNCH=1'] if enabled else []
        executable=temp/('verify' if enabled else 'default')
        subprocess.run(['cc',*flags,*config,*('-I'+str(p) for p in includes),str(fixture),str(Path(args.libpxa).resolve()),'-o',str(executable)],check=True)
        subprocess.run([str(executable)],cwd=temp,check=True)
