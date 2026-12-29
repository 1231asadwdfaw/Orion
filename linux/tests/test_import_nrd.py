"""Exercises the importer against temporary instances, with no Vulkan device."""
import contextlib
import fcntl
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from import_nrd import transfer


class ImportTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.game = Path(tmp.name) / 'game'
        self.target = self.game / 'config/rtx-settings.json'
        self.target.parent.mkdir(parents=True)
        self.source = Path(tmp.name) / 'rtest-client.toml'
        self.source.write_text('''nrdEnabled = true
nrdStrength = 0.35
nrdDenoisingRange = 60000
nrdHitDistanceReconstruction = "area_5x5"
nrdMaxAccumulatedFrameNum = 3
nrdAntiFirefly = false
nrdSpecularPrepassBlurRadius = "invalid"
nrdConvergenceBase = nan
nrdDiffusePrepassBlurRadius = 150
''')
        self.original = dict(denoiserMode=2, other=[3, '值'],
                             nrd=dict(denoisingRange=2048, custom=7, specularPrepassBlurRadius=19))
        self.target.write_text(json.dumps(self.original))

    def test_preview_apply_repeat(self):
        original, src = self.target.read_bytes(), self.source.read_bytes()
        with contextlib.redirect_stdout(io.StringIO()):
            transfer(self.source, self.game)
            self.assertEqual(self.target.read_bytes(), original)
            self.assertFalse(list(self.target.parent.glob('*.bak')))
            transfer(self.source, self.game, True)
            transfer(self.source, self.game, True)
        self.assertEqual(self.source.read_bytes(), src)
        self.assertEqual([p.read_bytes() for p in self.target.parent.glob('*.bak')], [original])
        self.original['nrd'].update(strength=.35, maxAccumulatedFrameNum=3,
                                    maxFastAccumulatedFrameNum=3, historyFixFrameNum=2,
                                    antiFirefly=False, diffusePrepassBlurRadius=96)
        self.assertEqual(json.loads(self.target.read_bytes()), self.original)

    def test_lock(self):
        with (self.game / '.orion.lock').open('a') as lock, contextlib.redirect_stdout(io.StringIO()):
            fcntl.flock(lock, fcntl.LOCK_EX)
            with self.assertRaises(BlockingIOError):
                transfer(self.source, self.game, True)
        self.assertEqual(json.loads(self.target.read_bytes()), self.original)
        self.assertFalse(list(self.target.parent.glob('*.bak')))

    def test_unrecognized(self):
        self.source.write_text('nrdEntityEnabled = true\n')
        with self.assertRaises(ValueError):
            transfer(self.source, self.game, True)
        self.assertEqual(json.loads(self.target.read_bytes()), self.original)


if __name__ == '__main__':
    unittest.main()
