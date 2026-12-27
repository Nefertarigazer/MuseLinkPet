"""One fixed, side-effect-free endurance probe. Never executes user code."""
import json
import os
from pathlib import Path
import sys
import time


def write(path, obj):
    path = Path(path)
    tmp = path.with_name('.' + path.name + '.' + str(os.getpid()) + '.tmp')
    with tmp.open('w', encoding='utf-8') as f:
        json.dump(obj, f, sort_keys=True)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def run(directory, clock=time.time, sleep=time.sleep):
    directory = Path(directory)
    intent = json.loads((directory / 'intent.json').read_bytes())
    start = clock()
    if intent['deadline'] - start > 720 or intent['deadline'] - start < 0 or start > intent['deadline']:
        raise ValueError('invalid probe budget')
    # Exclusive file is never removed, including after process death.
    with (directory / 'started').open('x') as f:
        f.write(str(start))
    state = {**intent, 'started': start, 'pid': os.getpid()}
    while True:
        now = clock()
        state['heartbeat'] = now
        if (directory / 'cancel').exists():
            state['result'] = 'cancelled'
        elif now < start or now >= intent['deadline']:
            state['result'] = 'expired'
        elif now - start >= 610:
            state['result'] = 'ok'
        write(directory / 'progress.json', state)
        if 'result' in state:
            return
        sleep(10)


if __name__ == '__main__':
    run(Path(sys.argv[1]))
