import contextlib
import csv
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from record import parse, coverage_row

LINE = ('[NRD-COVERAGE] cameraFrame=33 width=10 height=10 split=60 skyRange=20 '
        'unsplit=10 badGuide=2 diffuseHit=21 moving=2 residual10=1 softLimit=0 lod=8')


class TestCoverage(unittest.TestCase):
    def test_incomplete_and_overflow(self):
        self.assertIsNone(coverage_row(LINE[:-3], 1))
        self.assertIsNone(coverage_row(LINE.replace('lod=8', 'lod=9'), 1))
        self.assertIsNone(coverage_row(LINE.replace('Hit=21', 'Hit=61'), 1))

    def test_lod_subset(self):
        row = coverage_row(LINE + ' lodSplit=12', 1)
        self.assertEqual(row['lodCoveragePct'], 60)
        self.assertEqual(row['splitPct'], 60)
        self.assertEqual(coverage_row(LINE, 1)['lodSplit'], 0)
        self.assertIsNone(coverage_row(LINE + ' lodSplit=40', 1))

    def test_night_cache_is_a_subset_of_split_lod(self):
        line = LINE + ' lodSplit=12'
        self.assertEqual(coverage_row(line, 1)['lodNightCache'], 0)
        row = coverage_row(line + ' lodNightCache=5', 1)
        self.assertEqual(row['lodNightCache'], 5)
        self.assertEqual(row['lodCoveragePct'], 60)
        for value in ('13', '-1', '0.5'):
            self.assertIsNone(coverage_row(line + ' lodNightCache=' + value, 1))

    def test_weighted_after_resize(self):
        empty = ('[NRD-COVERAGE] cameraFrame=1 width=10 height=20 split=0 skyRange=200 '
                 'unsplit=0 badGuide=0 diffuseHit=0 moving=0 residual10=0 softLimit=0 lod=0')
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(io.StringIO()):
            path = Path(d)
            (path/'client.log').write_text('\n'.join([LINE, empty, LINE[:-3]]))
            parse(path)
            with (path/'nrd_coverage.csv').open() as f:
                first, second = csv.DictReader(f)
            self.assertEqual(float(first['diffuseHitPctOfSplit']), 35)
            self.assertEqual(second['movingPctOfSplit'], '')
            summary = json.loads((path/'summary.json').read_text())
            self.assertEqual(summary['split_pixel_pct'], 20)
            self.assertEqual(summary['coverage_rejected'], 1)

    def test_fsr4_output_and_timing(self):
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(io.StringIO()):
            path = Path(d)
            (path/'client.log').write_text(
                '[Orion] [FSR4] recorded render=640x360 -> output=960x540 input=REBLUR reset=1\n'
                '[07:00:00] [FRAME BUDGET] frames=60 avgIntervalMs=20.0\n'
                '[Orion] [PERF L10 GPU] frame=61 win=60 dispatch=640x360 avgMs frame=19.5 fsr4=1.2\n'
                '[Orion] [FSR4] linear fallback: test\n'
                '[Orion] [NRD-BLIT] blit\n'
                '[07:00:01] [FRAME BUDGET] frames=60 avgIntervalMs=21.0\n')
            parse(path)
            with (path/'frames.csv').open() as f:
                self.assertEqual([r['output_at_log'] for r in csv.DictReader(f)], ['REBLUR+FSR4', 'REBLUR'])
            with (path/'gpu_avg_ms.csv').open() as f:
                self.assertEqual(next(csv.DictReader(f))['fsr4'], '1.2')
            summary = json.loads((path/'summary.json').read_text())
            self.assertTrue(summary['fsr4_seen'])
            self.assertEqual(summary['fsr4_fallbacks'], 1)
