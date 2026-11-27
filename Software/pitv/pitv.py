#!/usr/bin/python3
# -*- coding: utf-8 -*-

# pitv service: video for PiTV on the Amiga, as HAM6 frames written
# straight into PiTV's two bitplane buffers in A314 chip memory.
#
# The frames come from pitvham, which turns RGB frames into HAM6 (16
# colours chosen for each frame). For now the source is pitvham's own test
# pattern; a DVB-T tuner (an RTL2832U stick) is to follow.
#
# Amiga -> Pi:
#   'H' version width.w height.w rate.w buffer0.l buffer1.l
#                         PiTV is ready: its screen, its vertical blank rate
#                         (50 or 60) and the addresses of its two buffers
#   'F' buffer.b vblank.l  fill this buffer with the next frame
# Pi -> Amiga:
#   'S' colours (16 words) the buffer has been filled: show it
#   'N'                   no frame this time
#   'T' text              a message for the user

import fcntl
import logging
import os
import select
import struct
import subprocess
import sys
import time

from a314d import A314d

logging.basicConfig(format = '%(levelname)s, %(asctime)s, %(name)s, line %(lineno)d: %(message)s')
logger = logging.getLogger(__name__)
logger.setLevel(logging.INFO)

SERVICE_NAME = 'pitv'
PROTOCOL_VERSION = 1
WIDTH = 320
HEIGHTS = (200, 256)
DEPTH = 6
COLOURS = 16

PITVHAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pitvham')


class Session(object):
    def __init__(self, service, stream_id):
        self.service = service
        self.stream_id = stream_id
        self.buffers = None
        self.helper = None
        self.inbuf = b''
        self.latest = None          # the newest whole frame from pitvham
        self.wanted = None          # the buffer PiTV asked to have filled
        self.writing = False
        self.frames = 0

    def send(self, data):
        self.service.a314d.send_data(self.stream_id, data)

    def hello(self, data):
        if len(data) < 16:
            return False
        version, width, height, rate, b0, b1 = struct.unpack('>BHHHII', data[1:16])
        if version != PROTOCOL_VERSION or width != WIDTH or height not in HEIGHTS:
            logger.warning('PiTV asked for an unknown format: version %d, %dx%d', version, width, height)
            self.send(b'TPiTV and the pitv service on the Pi are different versions')
            return False
        self.width, self.height, self.rate = width, height, rate
        self.frame_size = COLOURS * 2 + width * height // 8 * DEPTH
        self.buffers = (b0, b1)
        self.helper = subprocess.Popen([PITVHAM, str(width), str(height), '--test'],
            stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
        fl = fcntl.fcntl(self.helper.stdout, fcntl.F_GETFL)
        fcntl.fcntl(self.helper.stdout, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        logger.info('PiTV connected: %dx%d HAM6, %d Hz', width, height, rate)
        return True

    def process_msg_data(self, data):
        if not data:
            return
        if self.buffers is None:
            if data[:1] != b'H' or not self.hello(data):
                self.service.reset(self)
            return
        if data[:1] == b'F' and len(data) >= 2 and data[1] in (0, 1):
            self.wanted = data[1]
            self.serve()

    def read_helper(self):
        """Keeps the newest whole frame (older ones are dropped: PiTV shows
        what is current)"""
        try:
            chunk = os.read(self.helper.stdout.fileno(), 1 << 20)
        except BlockingIOError:
            return
        if not chunk:
            logger.warning('pitvham ended')
            self.send(b'TThe video source has ended')
            self.service.reset(self)
            return
        self.inbuf += chunk
        while len(self.inbuf) >= self.frame_size:
            self.latest = self.inbuf[:self.frame_size]
            self.inbuf = self.inbuf[self.frame_size:]
        self.serve()

    def serve(self):
        if self.wanted is None or self.latest is None or self.writing:
            return
        frame, self.latest = self.latest, None
        self.colours = frame[:COLOURS * 2]
        # Only ever the buffer PiTV named, and only as much as it allocated
        self.service.write_mem(self, self.buffers[self.wanted], frame[COLOURS * 2:])
        self.writing = True

    def written(self):
        self.writing = False
        self.wanted = None
        self.frames += 1
        self.send(b'S' + self.colours)

    def close(self):
        if self.helper:
            self.helper.kill()
            self.helper.wait()
            self.helper = None
        logger.info('PiTV disconnected after %d frames', self.frames)


class Service(object):
    def __init__(self):
        self.a314d = A314d(SERVICE_NAME)
        self.sessions = {}
        self.writing_for = None     # the session whose write_mem is under way

    def reset(self, session):
        self.a314d.send_reset(session.stream_id)
        self.end(session)

    def end(self, session):
        session.close()
        self.sessions.pop(session.stream_id, None)

    def write_mem(self, session, address, data):
        self.writing_for = session
        self.a314d.send_write_mem_req(address, data)

    def handle_drv(self):
        stream_id, ptype, payload = self.a314d.wait_for_msg()
        a = self.a314d
        if ptype == a.MSG_CONNECT:
            if payload == SERVICE_NAME.encode() and not self.sessions:
                self.sessions[stream_id] = Session(self, stream_id)
                a.send_connect_response(stream_id, 0)
            else:
                a.send_connect_response(stream_id, 3)
        elif ptype == a.MSG_WRITE_MEM_RES:
            s, self.writing_for = self.writing_for, None
            if s and s.stream_id in self.sessions:
                s.written()
        elif stream_id in self.sessions:
            s = self.sessions[stream_id]
            if ptype == a.MSG_DATA:
                s.process_msg_data(payload)
            elif ptype == a.MSG_EOS:
                a.send_eos(stream_id)
                self.end(s)
            elif ptype == a.MSG_RESET:
                self.end(s)

    def run(self):
        logger.info('pitv service is running')
        while True:
            fds = [self.a314d] + [s.helper.stdout for s in self.sessions.values() if s.helper]
            readable, _, _ = select.select(fds, [], [], 5.0)
            for fd in readable:
                if fd is self.a314d:
                    self.handle_drv()
                else:
                    for s in list(self.sessions.values()):
                        if s.helper and s.helper.stdout is fd:
                            s.read_helper()


if __name__ == '__main__':
    Service().run()
