# XZile visual-only speech helper. SPDX-License-Identifier: GPL-3.0-or-later
import base64
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import time
from collections import deque

import cv2
import numpy as np

ROOT = Path.home() / '.xzile.d' / 'lipread'
AVSR = 'https://huggingface.co/eschmechel/auto-avsr-lrs3-vsr-int8-onnx/resolve/main/'
FACE = 'https://storage.googleapis.com/mediapipe-models/face_detector/blaze_face_short_range/float16/1/'
MODEL = 'lipread_ctc.int8.onnx'
FPS = 25
LIMIT = 500  # Position table in the quantized encoder.


def setup():
    for name, url, digest in [
        (MODEL, AVSR + MODEL, 'da02d72ee472eb3d7d50f7dd309bfe81973acb4cac8bb770dd86aa97872f195b'),
        ('tokens.json', AVSR + 'tokens.json', '97f0f20cfebadaf51f7cdb9e7a26835fa0fbd6a956701434e899a4f9934d979c'),
        ('face.tflite', FACE + 'blaze_face_short_range.tflite', 'b4578f35940bf5a1a655214a1cce5cab13eba73c1297cd78e1a04c2380b0152f'),
    ]:
        path = ROOT / name
        if path.is_file():
            continue
        emit('setup Downloading ' + ('Auto-AVSR (203 MB)' if name == MODEL else name))
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            download = Path(tmp) / name
            subprocess.run(['curl', '-fsSL', '--retry', '3', '-o', download, url], check=True)
            with download.open('rb') as f:
                if hashlib.file_digest(f, 'sha256').hexdigest() != digest:
                    raise ValueError('Checksum mismatch: ' + name)
            download.replace(path)


def emit(message):
    print('@xzs', message, flush=True)


def mouth(rgb, detector, history):
    import mediapipe as mp
    faces = detector.detect(mp.Image(image_format=mp.ImageFormat.SRGB, data=rgb)).detections
    if len(faces) != 1:
        history.clear()
        return None
    h, w = rgb.shape[:2]
    points = np.array([(p.x * w, p.y * h) for p in faces[0].keypoints[:4]])
    # Smooth scale and rotation while following the current head position.
    center = points.mean(axis=0)
    history.append(points - center)
    stable = np.mean(history, axis=0) + center
    # Eye, nose and lip centroids from Auto-AVSR's 20words_mean_face.npy.
    reference = np.array([[102.07, 94.27], [156.36, 93.58], [129, 135.90], [129.31, 157.82]])
    transform, _ = cv2.estimateAffinePartial2D(stable, reference, method=cv2.LMEDS)
    if transform is None:
        return None
    transform[:, 2] = 44 - transform[:, :2] @ stable[3]
    patch = cv2.warpAffine(rgb, transform, (88, 88))
    return cv2.cvtColor(patch, cv2.COLOR_RGB2GRAY)


def preview(rgb, patch, ms):
    # Mirror only the viewfinder. The inset is the actual unmirrored model input.
    h, w = rgb.shape[:2]
    scale = min(96 / w, 72 / h)
    small = cv2.resize(rgb, (round(w * scale), round(h * scale)), interpolation=cv2.INTER_AREA)
    frame = np.zeros((72, 96, 3), np.uint8)
    y, x = (72 - small.shape[0]) // 2, (96 - small.shape[1]) // 2
    frame[y:y+small.shape[0], x:x+small.shape[1]] = small[:, ::-1]
    if patch is not None:
        frame[-26:, -26:] = (65, 225, 165)
        frame[-24:, -24:] = cv2.resize(patch, (24, 24))[:, :, None]
    emit(f'frame {ms} {int(patch is not None)} ' + base64.b64encode(frame).decode())


def record():
    import mediapipe as mp
    stopped = False

    def stop(*_):
        nonlocal stopped
        stopped = True

    signal.signal(signal.SIGUSR1, stop)
    options = mp.tasks.vision.FaceDetectorOptions(
        base_options=mp.tasks.BaseOptions(model_asset_path=str(ROOT / 'face.tflite')))
    crops = []
    history = deque(maxlen=13)
    start = None
    next_preview = 0
    with mp.tasks.vision.FaceDetector.create_from_options(options) as detector:
        clip = os.getenv('XZILE_LIPREAD_FILE')
        camera = cv2.VideoCapture(clip or int(os.getenv('XZILE_CAMERA', '0')))
        try:
            if not camera.isOpened():
                raise RuntimeError('Cannot open camera. Check camera permission and XZILE_CAMERA.')
            if not clip:
                camera.set(cv2.CAP_PROP_FPS, 30)
            while not stopped:
                ok, image = camera.read()
                if not ok:
                    if clip:
                        break
                    raise RuntimeError('Camera stopped delivering frames')
                now = time.monotonic()
                if start is None:
                    start = now
                    emit('state recording')
                elapsed = now - start
                if clip:
                    elapsed = camera.get(cv2.CAP_PROP_POS_MSEC) / 1000
                    time.sleep(max(0, min(elapsed, LIMIT / FPS) + start - now))
                if stopped or elapsed >= LIMIT / FPS:
                    break
                slot = int(elapsed * FPS)
                if slot < len(crops):
                    continue
                rgb = cv2.cvtColor(image, cv2.COLOR_BGR2RGB)
                patch = mouth(rgb, detector, history)
                crops.extend([None] * (slot - len(crops)))
                crops.append(patch)
                if elapsed >= next_preview:
                    preview(rgb, patch, int(elapsed * 1000))
                    next_preview = elapsed + 0.1
        finally:
            camera.release()
    # Trim untracked ends and interpolate brief misses at 25 fps.
    valid = [i for i, crop in enumerate(crops) if crop is not None]
    if len(valid) < 8:
        raise RuntimeError('Face the camera alone and mouth a longer phrase')
    for a, b in zip(valid, valid[1:]):
        if b - a > FPS // 2:
            raise RuntimeError('Lost face tracking. Keep your mouth in view and retry.')
        for i in range(a + 1, b):
            ratio = (i - a) / (b - a)
            crops[i] = cv2.addWeighted(crops[a], 1 - ratio, crops[b], ratio, 0)
    return crops[valid[0]:valid[-1]+1]


def transcribe(crops):
    emit('state loading')
    import onnxruntime as ort
    options = ort.SessionOptions()
    options.intra_op_num_threads = min(4, os.cpu_count() or 1)
    session = ort.InferenceSession(str(ROOT / MODEL), options, providers=['CPUExecutionProvider'])
    tokens = json.loads((ROOT / 'tokens.json').read_text())
    emit('state transcribing')
    video = (np.asarray(crops, dtype=np.float32) / 255 - 0.421) / 0.165
    scores, = session.run(['log_probs'], {'video': video[None, None]})
    # Greedy CTC: collapse repeats before removing blanks and EOS.
    ids = scores.argmax(axis=-1)
    pieces = [tokens[i] for j, i in enumerate(ids) if i not in (0, len(tokens)-1)
              and (not j or i != ids[j-1])]
    text = ''.join(pieces).replace('▁', ' ').strip().lower()
    emit('text ' + text if text else 'empty')


def forward(peer):
    # The speech protocol uses a different request byte for video so mixing
    # up two forwarded sockets cannot open the wrong device.
    peer.settimeout(5)
    peer.sendall(b'?')
    if peer.recv(1) != b'V':
        return
    with subprocess.Popen([sys.executable, '-I', __file__, 'record'], stdout=subprocess.PIPE) as worker:
        try:
            while True:
                ready, _, _ = select.select([peer, worker.stdout], [], [])
                if peer in ready:
                    if peer.recv(1) != b'S':
                        return
                    worker.send_signal(signal.SIGUSR1)
                if worker.stdout in ready:
                    data = os.read(worker.stdout.fileno(), 32768)
                    if not data:
                        peer.sendall(b'\0' if worker.wait() == 0 else b'\1')
                        return
                    peer.sendall(data)
        finally:
            worker.kill()


def serve(path):
    parent = path.parent.stat()
    if parent.st_uid != os.getuid() or parent.st_mode & 0o077:
        sys.exit('Use a private socket directory (chmod 700)')
    os.umask(0o077)
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(path))
        listener.listen()
        try:
            while True:
                with listener.accept()[0] as peer:
                    try:
                        forward(peer)
                    except (ConnectionError, TimeoutError):
                        pass  # SSH disconnected or stopped reading.
        finally:
            path.unlink(missing_ok=True)


if __name__ == '__main__':
    try:
        if len(sys.argv) == 3 and sys.argv[1] == 'serve':
            signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
            setup()
            serve(Path(sys.argv[2]))
        elif sys.argv[1:] == ['record']:
            setup()
            emit('setup Opening camera')
            transcribe(record())
        else:
            sys.exit('Usage: xzile-lipread record|serve SOCKET')
    except Exception as error:
        emit('error ' + ' '.join(str(error).splitlines()))
        sys.exit(1)
