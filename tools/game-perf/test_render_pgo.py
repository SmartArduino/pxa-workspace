import base64
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import render_pgo


def frame(kind, payload):
    return SimpleNamespace(kind=kind, payload=payload)


def profile(count):
    header = b'adcg*26B' + bytes(8)
    return header + struct.pack('<IiIiQI', 0x01A10000, -8, 0x01A10000, 8, count, 0)


def transfer(data):
    return [frame('META', 'raster.c.gcda'),
            frame('DATA', '0\t' + base64.b64encode(data[:16]).decode()),
            frame('DATA', '16\t' + base64.b64encode(data[16:]).decode()),
            frame('FILEEND', f'{len(data)}\t{zlib.crc32(data):08x}'),
            frame('OK', 'gcda')]


class ProfileTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.build = Path(temp.name)
        (self.build / 'pxa_esp_platform.elf').write_bytes(b'training')
        self.info = dict(board='espp4-a', serial='test', elf_sha256=hashlib.sha256(b'training').hexdigest())
        (self.build / 'pxa-pgo.id').write_text('a' * 64)
        record = dict(command='gcc -fprofile-info-section=.pxa_gcov', file='/src/raster.c',
                      output=str(self.build / 'obj/raster.c.obj'))
        (self.build / 'compile_commands.json').write_text(json.dumps([record]))
        self.destination = self.build / 'pxa-pgo'

    def test_publish_complete_set_only_once(self):
        data = profile(72)
        render_pgo.save_profile(self.build, self.info, transfer(data))
        self.assertEqual((self.destination / 'obj#raster.c.gcda').read_bytes(), data)
        manifest = json.loads((self.destination / 'manifest.json').read_text())
        self.assertEqual(manifest['files']['raster.c']['sha256'], hashlib.sha256(data).hexdigest())
        self.assertEqual(manifest['profile_id'], 'a' * 64)
        with self.assertRaises(FileExistsError):
            render_pgo.save_profile(self.build, self.info, transfer(profile(42)))

    def test_wrong_image(self):
        with self.assertRaisesRegex(ValueError, 'ELF'):
            render_pgo.save_profile(self.build, dict(self.info, elf_sha256='b' * 64), transfer(profile(1)))
        self.assertFalse(self.destination.exists())

    def test_reject_invalid_transfer(self):
        original = transfer(profile(1))
        for frames in (original[:-1], original[:1] + original[2:], original[:-1] + original,
                       [frame('META', '../raster.c.gcda')] + original[1:],
                       original[:1] + [frame('DATA', '0\t!')] + original[2:],
                       original[:-2] + [frame('FILEEND', '40\t00000000'), original[-1]],
                       transfer(profile(0)), transfer(profile(1)[:-4]), transfer(b'bad gcda'),
                       transfer(profile(1).replace(b'*26B', b'*15B')),
                       [original[-1]]):
            with self.subTest(frames=frames), self.assertRaises(ValueError):
                render_pgo.save_profile(self.build, self.info, frames)
            self.assertFalse(self.destination.exists())

    def test_no_export_while_game_active(self):
        responses = {'INFO': [frame('OK', 'serial=test;elf_sha256=' + self.info['elf_sha256'])],
                     'PACKAGES': [frame('PKG', 'runner\tactive=1;enabled=1')]}
        client = SimpleNamespace(request=responses.__getitem__)
        with self.assertRaisesRegex(RuntimeError, 'wrong device'):
            render_pgo.collect(client, self.build, 'other')
        with self.assertRaisesRegex(RuntimeError, 'stop running'):
            render_pgo.collect(client, self.build, 'test')

    def test_collect_idle_device(self):
        responses = {'INFO': [frame('OK', ';'.join(f'{key}={value}' for key, value in self.info.items()))],
                     'PACKAGES': [frame('PKG', 'runner\tactive=0;enabled=1')],
                     'PERF PGO': transfer(profile(9))}
        client = SimpleNamespace(request=lambda command, **kwargs: responses[command])
        render_pgo.collect(client, self.build, 'test')
        self.assertEqual((self.destination / 'obj#raster.c.gcda').read_bytes(), profile(9))

    def test_relative_compile_output(self):
        record = dict(command='gcc -fprofile-info-section=.pxa_gcov', file='/src/raster.c',
                      directory=str(self.build), output='obj/raster.c.obj')
        database = self.build / 'compile_commands.json'
        database.write_text(json.dumps([record]))
        self.assertEqual(render_pgo.profile_names(self.build), {'raster.c': 'obj#raster.c.gcda'})
        record['output'] = '../raster.c.obj'
        database.write_text(json.dumps([record]))
        with self.assertRaises(ValueError):
            render_pgo.profile_names(self.build)


if __name__ == '__main__':
    unittest.main()
