"""Check the readback counters from nrd-test --guides against the fixture."""
import csv
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from record import coverage_row, log_lines


def check(directory):
    samples = []
    for view in ('coverage', 'residual', 'hit', 'motion', 'checker'):
        path = directory / (view + '.log')
        rows = [coverage_row(line, n) for n, line in log_lines(path) if '[NRD-COVERAGE]' in line]
        if len(rows) != 3 or 'Validation errors=0' not in path.read_text():
            raise ValueError(f'{view} incomplete')
        for frame, row in enumerate(rows):
            invalid = int(frame > 0)
            columns = dict(split=238-invalid, skyRange=2, unsplit=15, lod=2, lodSplit=1,
                           badGuide=invalid, diffuseHit=1, moving=invalid, residual10=2, softLimit=1)
            expected = dict(width=257, height=145, cameraFrame=frame,
                            **{name: count * 145 for name, count in columns.items()})
            if view == 'checker':
                skipped = 72 + (frame % 2)
                for key in ('split','lodSplit','residual10'):
                    expected[key] -= skipped
                expected['lod'] += skipped
            expected['lodNightCache'] = expected['lodSplit'] if view == 'checker' else 0
            if not row or any(row[k] != v for k, v in expected.items()):
                raise ValueError(f'{view} frame {frame}: {row} expected {expected}')
            samples.append(dict(view=view, **row))
    with (directory/'synthetic_coverage.csv').open('w', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=samples[0])
        writer.writeheader()
        writer.writerows(samples)
    print('Verified 15 synthetic coverage samples, including history restart and odd extent')


if __name__ == '__main__':
    check(Path(sys.argv[1]))
