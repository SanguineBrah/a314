#!/usr/bin/python3
# -*- coding: utf-8 -*-

# pitv service: plays films and TV from a Jellyfin server on the Amiga, in
# HAM6, with the sound through PiAudio.
#
# The Jellyfin server transcodes the item to a small H.264 stream; ffmpeg
# on the Pi decodes it, scales the picture to the Amiga's screen and the
# sound to PiAudio's format. pitvham turns each
# frame into HAM6, and the service writes it straight into one of PiTV's
# bitplane buffers in A314 chip memory.
#
# PiTV shows each frame for a whole number of vertical blanks, which the
# service gives with it. An item whose frame rate is close to half the
# vertical blank rate (a film, 23.976 or 24, on a PAL Amiga's 25) is played
# that much faster, as PAL television does, with the sound's tempo changed
# to match: every frame is shown for 2 vertical blanks. Other rates are
# shown at their own rate, the frames held for 2 or 3 (24 on NTSC, the
# 3:2 pulldown of NTSC television) or 1 or 2 vertical blanks (30 on PAL);
# 50 and 60 are halved first.
#
# Picture and sound stay together because the sound sets the pace: ffmpeg
# writes it into PiAudio's pipe, which empties only as fast as the Amiga
# plays it, so the frames come out at the same pace and are shown after
# PiAudio's buffering delay (av_delay). Without PiAudio, PiTV's requests
# set the pace: the service takes frames from ffmpeg only as PiTV asks.
#
# Settings: /etc/opt/a314/pitv.conf (JSON), e.g.
#   {"server": "http://192.168.1.2:8096", "user": "amiga", "password": "...",
#    "autoplay": true}
# autoplay: when an episode of a series ends, the next one plays (default:
# off; PiTV's settings window sets it).
#
# Messages are framed: a type byte, a length byte, then that many bytes.
# Items are named by keys, "#<n>", which the service gives out as it lists
# them (a Jellyfin item id works too).
# Amiga -> Pi:
#   'L' [key]              list the libraries, or what is in a folder
#   'Q' text               find films, series and episodes
#   'H' version width.w height.w rate.w buffer.l...  (two to four buffers)
#                         PiTV's screen, its vertical blank rate (50 or 60)
#                         and the addresses of its two buffers: before 'P'
#   'P' key                play an item
#   'F' buffer.b           fill this buffer with the next frame
#   'X'                    stop playing (answered with 'E')
#   'Y' pause.b            pause (1) or go on (0)
#   'J' how.b value.l      jump: how 0, value seconds on (or back, below 0);
#                         how 1, to value thousandths of the item's length
#   'W'                    where playing is (answered with 'O')
#   'V' step.b             play the next episode of the series (1) or the
#                         one before (255)
#   'G'                    the settings (answered with 'C')
#   'C' server TAB user TAB password TAB autoplay
#                         new settings (autoplay '1' or '0'): they are
#                         tried, and saved if the server accepts them
#                         (answered with 'K')
# Pi -> Amiga:
#   'I' kind key.w name    an entry of a list; kind 'F' (a folder) or 'V'
#   'D' count.w            the end of a list
#   'S' colours (16 words) hold.b
#                         the buffer has been filled: show it, for hold
#                         vertical blanks
#   'N'                    no frame this time
#   'E'                    playing has ended (nothing more will be written)
#   'O' position.l length.l state.b episodes.b
#                         where playing is, and the item's length, in
#                         seconds (length 0: not known); state 0 playing,
#                         1 paused, 2 starting; episodes: bit 0, there is
#                         an episode before this one, bit 1, one after
#   'T' text               a message for the user
#   'C' server TAB user TAB autoplay
#                         the settings (not the password)
#   'K' ok.b               the new settings were saved (1) or not (0),
#                         after a 'T' that says why

import collections
from fractions import Fraction
import errno
import fcntl
import json
import logging
import os
import select
import signal
import struct
import subprocess
import time
import unicodedata
import urllib.parse
import urllib.request
import uuid

from a314d import A314d

logging.basicConfig(format = '%(levelname)s, %(asctime)s, %(name)s, line %(lineno)d: %(message)s')
logger = logging.getLogger(__name__)
logger.setLevel(logging.INFO)

SERVICE_NAME = 'pitv'
PROTOCOL_VERSION = 5
WIDTH = 320
HEIGHTS = (200, 256)
DEPTH = 6
COLOURS = 16
FPS = 25                        # frames a second shown (50 Hz / 2); 30 on NTSC
SPEED_RANGE = 0.06              # a source this close to it is played at its speed
MAX_LAG = 6                     # frames behind before some are left out
AHEAD = 3                       # frames read ahead without sound

CONFIG_FILE = '/etc/opt/a314/pitv.conf'
PIAUDIO_PIPE = '/tmp/piaudio_pipe'
PIAUDIO_RATE = 18000            # PiAudio's format: 8-bit signed stereo
AV_DELAY = 0.25                 # seconds; PiAudio's buffering

MAX_ENTRIES = 1000              # in one list; more can be found with 'Q'
NAME_LEN = 60
SKIP_LIBRARIES = ('music', 'books', 'photos', 'livetv', 'playlists')

PITVHAM = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'pitvham')
VERSION = '0.2'


def save_config(config):
    """Writes the settings over the file (which install-pi.sh makes, for
    the A314 user to write, and nobody else to read)"""
    with open(CONFIG_FILE, 'r+') as f:
        f.seek(0)
        f.write(json.dumps(config, indent=2) + '\n')
        f.truncate()


def load_config():
    try:
        with open(CONFIG_FILE) as f:
            return json.load(f)
    except (OSError, ValueError) as e:
        logger.warning('Cannot read %s: %s', CONFIG_FILE, e)
        return {}


class Failed(Exception):
    pass


class Jellyfin(object):
    """The few parts of Jellyfin's HTTP API that PiTV needs"""

    def __init__(self, config):
        self.server = config.get('server', '').rstrip('/')
        self.user = config.get('user', '')
        self.password = config.get('password', '')
        self.token = self.user_id = None
        if not self.server or not self.user:
            raise Failed('No Jellyfin server set up (see %s on the Pi)' % CONFIG_FILE)

    def auth_header(self):
        h = 'MediaBrowser Client="PiTV", Device="Amiga", DeviceId="pitv-%s", Version="%s"' % (
            os.uname().nodename, VERSION)
        if self.token:
            h += ', Token="%s"' % self.token
        return h

    def request(self, path, body=None):
        req = urllib.request.Request(self.server + path, headers={'Authorization': self.auth_header()})
        if body is not None:
            req.data = json.dumps(body).encode()
            req.add_header('Content-Type', 'application/json')
        try:
            with urllib.request.urlopen(req, timeout=15) as r:
                return json.load(r)
        except urllib.error.HTTPError as e:
            if e.code == 401:
                self.token = None
                raise Failed('The Jellyfin server did not accept the user name or password')
            raise Failed('The Jellyfin server said: %d %s' % (e.code, e.reason))
        except (OSError, ValueError) as e:
            raise Failed('Cannot reach the Jellyfin server (%s)' % e)

    def sign_in(self):
        if self.token:
            return
        r = self.request('/Users/AuthenticateByName', {'Username': self.user, 'Pw': self.password})
        self.token, self.user_id = r['AccessToken'], r['User']['Id']
        logger.info('Signed in to Jellyfin as %s', self.user)

    def items(self, query):
        self.sign_in()
        return self.request('/Users/%s/Items?%s' % (self.user_id, urllib.parse.urlencode(query)))['Items']

    def children(self, parent_id):
        """[(id, 'F' or 'V', name)]: the libraries, or what is in a folder"""
        self.sign_in()
        if parent_id is None:
            views = self.request('/Users/%s/Views' % self.user_id)['Items']
            return [(v['Id'], 'F', v['Name']) for v in views
                    if v.get('CollectionType') not in SKIP_LIBRARIES]
        items = self.items({'ParentId': parent_id, 'SortBy': 'SortName', 'Limit': MAX_ENTRIES,
            'Fields': 'ProductionYear', 'EnableImages': 'false', 'EnableUserData': 'false'})
        if items and all(i.get('IndexNumber') is not None for i in items):
            items.sort(key=lambda i: (i.get('ParentIndexNumber') or 0, i['IndexNumber']))
        return entries(items)

    def find(self, text):
        # Everywhere: with a library as ParentId, Jellyfin's search misses
        # most of what is in it
        query = {'SearchTerm': text, 'Recursive': 'true', 'Limit': 200,
            'IncludeItemTypes': 'Movie,Series,Episode', 'Fields': 'ProductionYear',
            'EnableImages': 'false', 'EnableUserData': 'false'}
        return entries(self.items(query))

    def video_info(self, item_id):
        """The item's frame rate (from its video stream), length in
        seconds and series (if it is an episode), each None if not known"""
        fps = length = series = None
        try:
            self.sign_in()
            item = self.request('/Users/%s/Items/%s' % (self.user_id, urllib.parse.quote(item_id)))
            if item.get('Type') == 'Episode':
                series = item.get('SeriesId')
            if item.get('RunTimeTicks'):
                length = item['RunTimeTicks'] / 1e7
            for ms in item.get('MediaStreams') or []:
                if ms.get('Type') == 'Video':
                    fps = float(ms.get('RealFrameRate') or ms.get('AverageFrameRate') or 0) or None
                    break
        except (Failed, ValueError, TypeError):
            pass
        return fps, length, series

    def episodes(self, series_id, item_id):
        """The series' episodes in order, as ids (the specials only if the
        item is one of them)"""
        try:
            found = self.request('/Shows/%s/Episodes?%s' % (urllib.parse.quote(series_id),
                urllib.parse.urlencode({'UserId': self.user_id, 'IsMissing': 'false',
                    'EnableImages': 'false', 'EnableUserData': 'false'})))['Items']
        except (Failed, ValueError, TypeError, KeyError):
            return []
        found = [e for e in found if e.get('LocationType') != 'Virtual']
        special = any(e['Id'] == item_id and e.get('ParentIndexNumber') == 0 for e in found)
        return [e['Id'] for e in found if special or e.get('ParentIndexNumber') != 0]

    def stream_url(self, item_id, max_width, max_height, start=0):
        self.sign_in()
        q = urllib.parse.urlencode({
            'Static': 'false', 'MediaSourceId': item_id,
            'VideoCodec': 'h264', 'AudioCodec': 'aac',
            'MaxWidth': max_width, 'MaxHeight': max_height, 'VideoBitrate': 700000,
            'AudioBitrate': 96000, 'AudioChannels': 2, 'TranscodingMaxAudioChannels': 2,
            'StartTimeTicks': int(start * 1e7), 'api_key': self.token,
            # A session of its own for each stream: otherwise Jellyfin may
            # give an earlier transcode of the item (from another place)
            'PlaySessionId': uuid.uuid4().hex})
        return '%s/Videos/%s/stream.ts?%s' % (self.server, urllib.parse.quote(item_id), q)


def entries(items):
    out = []
    for i in items:
        if i.get('IsFolder'):
            kind = 'F'
        elif i.get('MediaType') == 'Video':
            kind = 'V'
        else:
            continue
        name = i.get('Name', '?')
        if i.get('Type') == 'Episode' and i.get('IndexNumber') is not None:
            name = '%d. %s' % (i['IndexNumber'], name)
        elif i.get('Type') in ('Movie', 'Series') and i.get('ProductionYear'):
            name = '%s (%d)' % (name, i['ProductionYear'])
        out.append((i['Id'], kind, name))
    return out


def latin1(text):
    """text in ISO-8859-1, the Amiga's character set: other letters lose
    their accents, other characters become '?'"""
    out = []
    for c in text:
        if ord(c) < 256:
            out.append(c)
        else:
            base = unicodedata.normalize('NFKD', c)[0]
            out.append(base if ord(base) < 256 else {'\u2018': "'", '\u2019': "'",
                '\u201c': '"', '\u201d': '"', '\u2013': '-', '\u2014': '-',
                '\u2026': '...'}.get(c, '?'))
    return ''.join(out)


def piaudio_listening():
    """Whether PiAudio is reading its pipe (it is when PiAudio runs on the
    Amiga). Opening a pipe for writing without blocking fails when nothing
    reads it."""
    try:
        fd = os.open(PIAUDIO_PIPE, os.O_WRONLY | os.O_NONBLOCK)
    except OSError:
        return False
    os.close(fd)
    return True


def exact_rate(fps):
    """A frame rate as a fraction: 24000/1001 for 23.976"""
    if abs(fps - round(fps)) > 0.005 and abs(fps * 1.001 - round(fps * 1.001)) < 0.005:
        return Fraction(round(fps * 1.001) * 1000, 1001)
    return Fraction(fps).limit_denominator(100)


def frame_rate(source_fps, vrate):
    """The speed to play an item at, and the frame rate to show it at,
    on an Amiga whose vertical blank rate is vrate"""
    base = Fraction(vrate, 2)
    if not source_fps:
        return 1.0, base
    fps = exact_rate(source_fps)
    while fps > base * Fraction(5, 4):      # 50 and 60: every other frame
        fps /= 2
    if abs(base / fps - 1) <= SPEED_RANGE:
        return float(base / fps), base
    return 1.0, fps


class Player(object):
    """ffmpeg and pitvham for one item: HAM6 frames come out of
    pitvham's stdout"""

    def __init__(self, url, height, with_sound, source_fps, vrate):
        # The Amiga's lores pixels aren't square: the screen is 4:3. Scale
        # to fit it, keeping the picture's shape, and letterbox.
        h = height
        self.vrate = vrate
        self.speed, self.fps = frame_rate(source_fps, vrate)
        rate = 'fps=%d/%d' % (self.fps.numerator, self.fps.denominator)
        if self.speed != 1.0:
            rate = 'setpts=PTS/%.6f,' % self.speed + rate
        # Wider than 4:3: the full width, bars above and below; narrower:
        # the full height, bars at the sides (4:3 fills the screen)
        vf = (rate + ",scale='if(gt(dar,4/3),%d,trunc(%d*dar*3/4/2)*2)':"
              "'if(gt(dar,4/3),trunc(%d*4/3/dar/2)*2,%d)',"
              "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:black") % (WIDTH, WIDTH, h, h, WIDTH, h)
        # -y: PiAudio's pipe exists, and ffmpeg won't write to an existing
        # file without it
        cmd = ['ffmpeg', '-nostdin', '-y', '-loglevel', 'error']
        cmd += ['-i', url, '-map', '0:v:0', '-vf', vf, '-pix_fmt', 'rgb24', '-f', 'rawvideo', 'pipe:1']
        if with_sound:
            cmd += ['-map', '0:a:0?']
            if self.speed != 1.0:
                cmd += ['-af', 'atempo=%.6f' % self.speed]
            cmd += ['-ac', '2', '-ar', str(PIAUDIO_RATE), '-f', 's8', PIAUDIO_PIPE]
        self.ffmpeg = subprocess.Popen(cmd, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
        self.ham = subprocess.Popen([PITVHAM, str(WIDTH), str(height)], stdin=self.ffmpeg.stdout,
            stdout=subprocess.PIPE)
        self.ffmpeg.stdout.close()
        fl = fcntl.fcntl(self.ham.stdout, fcntl.F_GETFL)
        fcntl.fcntl(self.ham.stdout, fcntl.F_SETFL, fl | os.O_NONBLOCK)

    def hold(self, n):
        """How many vertical blanks frame n is shown for: frame n starts at
        the vertical blank nearest to its time"""
        def start(k):
            return int(k * self.vrate / self.fps + Fraction(1, 2))
        return start(n + 1) - start(n)

    def position(self, n):
        """The item's time at frame n, from the start of this player"""
        return float(n * self.speed / self.fps)

    def stop(self):
        for p in (self.ffmpeg, self.ham):
            if p.poll() is None:
                p.kill()
            p.wait()


class Stats(object):
    """With "stats": true in pitv.conf, a line in the log every 5 seconds
    while playing: how PiTV's requests come, how long they wait for a
    frame, how long writing one takes, and frames left out"""

    def __init__(self, on):
        self.on = bool(on)
        self.reset(time.monotonic())
        self.last_request = None

    def reset(self, now):
        self.since = now
        self.gaps, self.waits, self.writes = [], [], []
        self.skipped = 0

    def request(self):
        now = time.monotonic()
        if self.last_request is not None:
            self.gaps.append(now - self.last_request)
        self.last_request = self.requested = now

    def writing(self):
        self.write_start = time.monotonic()
        self.waits.append(self.write_start - self.requested)

    def written(self):
        now = time.monotonic()
        self.writes.append(now - self.write_start)
        if self.on and now - self.since >= 5:
            def ms(v):
                return '%.0f/%.0f/%.0f' % (min(v) * 1000, sum(v) / len(v) * 1000, max(v) * 1000) if v else '-'
            hist = {}
            for g in self.gaps:
                vb = int(round(g * 50))
                hist[vb] = hist.get(vb, 0) + 1
            logger.info('stats: %d frames in %.1f s; request gaps (vblanks) %s; '
                'wait for a frame ms min/avg/max %s; write %s; skipped %d', len(self.writes),
                now - self.since, ' '.join('%d:%d' % kv for kv in sorted(hist.items())),
                ms(self.waits), ms(self.writes), self.skipped)
            self.reset(now)


class Session(object):
    def __init__(self, service, stream_id):
        self.service = service
        self.stream_id = stream_id
        self.buffers = None
        self.player = None
        self.inbuf = b''
        self.frames = collections.deque()   # (when it may be shown, HAM frame)
        self.wanted = None                  # the buffer PiTV asked to have filled
        self.writing = False
        self.shown = 0
        self.config = load_config()
        self.stats = Stats(self.config.get('stats'))
        self.jellyfin = None
        self.item = None                    # the Jellyfin id of what is playing
        self.length = None
        self.start = 0.0                    # where the player started, in seconds
        self.read = 0                       # frames read from the player
        self.served = 0                     # and written into PiTV's buffers
        self.paused = False
        self.episodes = []                  # the series' episodes, if an episode is playing
        self.keys = []                      # Jellyfin ids; key n is keys[n - 1]
        self.delay = 0.0
        self.ending = False         # the item has ended: send 'E' when no write is under way

    def send(self, kind, payload=b''):
        self.service.a314d.send_data(self.stream_id, kind + bytes([len(payload)]) + payload)

    def tell(self, text):
        self.send(b'T', text.encode('latin-1', 'replace')[:250])

    def server(self):
        if not self.jellyfin:
            self.jellyfin = Jellyfin(self.config)
        return self.jellyfin

    def item_id(self, ref):
        """The Jellyfin id for '#<key>' (or an id itself); None for ''"""
        ref = ref.strip()
        if not ref:
            return None
        if ref.startswith('#'):
            try:
                return self.keys[int(ref[1:]) - 1]
            except (ValueError, IndexError):
                raise Failed('PiTV asked for an item the service does not know')
        return ref

    def key_for(self, item_id):
        self.keys.append(item_id)
        return len(self.keys)

    def send_list(self, found):
        found = found[:MAX_ENTRIES]
        for item_id, kind, name in found:
            data = latin1(name)[:NAME_LEN].encode('latin-1', 'replace')
            self.send(b'I', kind.encode() + struct.pack('>H', self.key_for(item_id) & 0xffff) + data)
        self.send(b'D', struct.pack('>H', len(found)))

    def settings(self, kind, payload):
        if kind == b'G':
            text = '%s\t%s\t%s' % (self.config.get('server', ''), self.config.get('user', ''),
                '1' if self.config.get('autoplay') else '0')
            self.send(b'C', latin1(text).encode('latin-1')[:250])
            return
        parts = payload.decode('latin-1').split('\t')
        if len(parts) not in (3, 4):
            return
        server, user, password = (p.strip() for p in parts[:3])
        if server and '://' not in server:
            server = 'http://' + server
        if server.count(':') < 2:
            server += ':8096'            # Jellyfin's port
        config = dict(self.config, server=server, user=user)
        if len(parts) == 4:
            config['autoplay'] = parts[3].strip() == '1'
        if password or not self.config.get('password'):
            config['password'] = password
        try:
            Jellyfin(config).sign_in()
            save_config(config)
        except Failed as e:
            self.tell(str(e))
            self.send(b'K', b'\0')
            return
        except OSError as e:
            self.tell('The settings could not be saved (%s)' % e.strerror)
            self.send(b'K', b'\0')
            return
        self.config, self.jellyfin, self.keys = config, None, []
        self.tell('Signed in to %s as %s' % (server, user))
        self.send(b'K', b'\1')

    def browse(self, kind, payload):
        if len(self.keys) > 30000:
            self.keys = []                  # keys are 16 bits; start again
        try:
            text = payload.decode('latin-1')
            if kind == b'L':
                self.send_list(self.server().children(self.item_id(text)))
            else:
                self.send_list(self.server().find(text.strip()))
        except Failed as e:
            self.tell(str(e))
            self.send(b'D', struct.pack('>H', 0))

    def hello(self, data):
        nbuf = (len(data) - 7) // 4
        if nbuf < 2 or nbuf > 4:
            return False
        version, width, height, rate = struct.unpack('>BHHH', data[:7])
        buffers = struct.unpack('>%dI' % nbuf, data[7:7 + 4 * nbuf])
        if version != PROTOCOL_VERSION or width != WIDTH or height not in HEIGHTS:
            logger.warning('PiTV asked for an unknown format: version %d, %dx%d', version, width, height)
            self.tell('PiTV and the pitv service on the Pi are different versions')
            return False
        self.height, self.rate = height, rate
        self.frame_size = COLOURS * 2 + WIDTH * height // 8 * DEPTH
        self.buffers = buffers
        logger.info('PiTV connected: %dx%d HAM6, %d Hz, %d buffers', WIDTH, height, rate, nbuf)
        return True

    def play(self, ref):
        self.stop()
        if self.buffers is None:
            self.tell('PiTV did not say where the frames go')
            self.end_item()
            return
        try:
            self.item = self.item_id(ref)
        except Failed as e:
            self.tell(str(e))
            self.end_item()
            return
        self.episodes = []
        self.play_item(self.item)

    def play_item(self, item_id, episode=False):
        """Plays an item from its start: one PiTV asked for, or (episode)
        the next episode or the one before"""
        self.item = item_id
        self.source_fps, self.length, series = self.server().video_info(item_id)
        if series and not episode:
            self.episodes = self.server().episodes(series, item_id)
        self.paused = False
        if not self.start_player(0.0):
            return
        p = self.player
        ref = item_id
        logger.info('Playing %s (%s fps, %s s; shown at %.3f fps%s), %s', ref, self.source_fps or '?',
            self.length and int(self.length) or '?', float(p.fps),
            ', %.2f%% faster' % ((p.speed - 1) * 100) if p.speed != 1.0 else '',
            'with sound' if self.sound else 'without sound (PiAudio not running)')
        if not self.sound and not episode:
            self.tell('No sound: start PiAudio on the Amiga for it')

    def start_player(self, start):
        """Starts playing the item from start (seconds)"""
        try:
            url = self.server().stream_url(self.item, 480, 360, start)
        except Failed as e:
            self.tell(str(e))
            self.end_item()
            return False
        self.start, self.read, self.served = start, 0, 0
        self.played = False
        self.last_due = 0
        self.sound = piaudio_listening()
        self.delay = float(self.config.get('av_delay', AV_DELAY)) if self.sound else 0.0
        rate = self.rate if self.rate in (50, 60) else 2 * FPS
        self.player = Player(url, self.height, self.sound, self.source_fps, rate)
        return True

    def stop(self):
        if self.player:
            self.player.stop()
            self.player = None
        self.inbuf = b''
        self.frames.clear()

    def position(self):
        """Where playing is: the time of the last frame given to PiTV"""
        if not self.player:
            return self.start
        return self.start + self.player.position(self.served)

    def pause(self, on):
        if not self.item or on == self.paused or (not self.player and not self.paused):
            return
        if on:
            # The player goes (it would go on filling PiAudio's pipe); a
            # new one starts where it was. PiTV's request waits.
            self.start = self.position()
            self.stop()
            self.paused = True
        else:
            self.paused = False
            self.start_player(self.start)

    def jump(self, how, value):
        if not self.item or (not self.player and not self.paused):
            return
        if how == 0:
            to = self.position() + value
        elif self.length:
            to = self.length * max(0, min(value, 1000)) / 1000
        else:
            return
        if self.length:
            to = min(to, self.length - 5)
        to = max(0.0, to)
        logger.info('Jump from %d s to %d s', self.position(), to)
        self.stop()
        if self.paused:
            self.start = to
        else:
            self.start_player(to)

    def next_episode(self):
        """The episode to play when this one ends, with autoplay on"""
        if not self.config.get('autoplay') or self.item not in self.episodes:
            return None
        n = self.episodes.index(self.item) + 1
        return self.episodes[n] if n < len(self.episodes) else None

    def episode(self, step):
        """Plays the next episode (step 1) or the one before (-1)"""
        if not self.item or self.item not in self.episodes or (not self.player and not self.paused):
            return
        n = self.episodes.index(self.item) + step
        if 0 <= n < len(self.episodes):
            logger.info('Episode %d of %d', n + 1, len(self.episodes))
            self.stop()
            self.play_item(self.episodes[n], episode=True)

    def where(self):
        state = 1 if self.paused else 2 if self.player and not self.served else 0
        flags = 0
        if self.item in self.episodes:
            n = self.episodes.index(self.item)
            flags = (1 if n > 0 else 0) | (2 if n < len(self.episodes) - 1 else 0)
        self.send(b'O', struct.pack('>IIBB', int(self.position()), int(self.length or 0), state, flags))

    def process_msg_data(self, data):
        while len(data) >= 2:
            kind, length = data[:1], data[1]
            payload, data = data[2:2 + length], data[2 + length:]
            try:
                self.message(kind, payload)
            except Exception:
                # A bug here mustn't take the service (and PiTV's stream)
                # down: say so, and end what was playing
                logger.exception('Error handling %r', kind)
                self.stop()
                self.tell('The pitv service had an error (see journalctl -u a314d on the Pi)')
                self.end_item()
            if self.stream_id not in self.service.sessions:
                break                       # reset: the rest is for nobody

    def message(self, kind, payload):
        if kind == b'H':
            if self.player or self.writing or not self.hello(payload):
                self.service.reset(self)
        elif kind in (b'L', b'Q'):
            self.browse(kind, payload)
        elif kind in (b'G', b'C'):
            self.settings(kind, payload)
        elif kind == b'P':
            self.play(payload.decode('latin-1'))
        elif kind == b'X':
            self.stop()
            self.end_item()
        elif kind == b'Y' and payload:
            self.pause(payload[0] == 1)
        elif kind == b'J' and len(payload) >= 5:
            how, value = struct.unpack('>Bi', payload[:5])
            self.jump(how, value)
        elif kind == b'W':
            self.where()
        elif kind == b'V' and payload:
            self.episode(1 if payload[0] == 1 else -1)
        elif kind == b'F' and payload and self.buffers and payload[0] < len(self.buffers):
            self.wanted = payload[0]
            self.stats.request()
            self.serve()

    def read_frames(self):
        try:
            chunk = os.read(self.player.ham.stdout.fileno(), 1 << 20)
        except BlockingIOError:
            return
        if not chunk:
            if self.played:
                logger.info('The item has ended')
                following = self.next_episode()
                if following:
                    # PiTV goes on showing frames, from the next episode
                    self.stop()
                    self.play_item(following, episode=True)
                    return
                self.item = None
            else:
                logger.warning('Nothing came from ffmpeg for the item')
                self.tell('This item could not be played')
            self.stop()
            self.end_item()
            return
        self.inbuf += chunk
        self.played = True
        now = time.monotonic()
        while len(self.inbuf) >= self.frame_size:
            # Frames come in bursts (ffmpeg writes while PiAudio's pipe has
            # room): each is shown a frame's time after the one before, but
            # never long after it came, so the picture follows the sound
            # Without sound, as soon as PiTV asks
            due = now + self.delay
            step = float(self.player.hold(self.read)) / self.rate
            if self.sound and self.last_due and due < self.last_due + step:
                due = self.last_due + step
                if due > now + self.delay + 0.3:
                    due = now + self.delay
            self.last_due = due
            self.frames.append((due, self.player.hold(self.read), self.inbuf[:self.frame_size]))
            self.read += 1
            if len(self.frames) > 50:               # the Amiga isn't asking
                self.frames.popleft()
            self.inbuf = self.inbuf[self.frame_size:]
        self.serve()

    def serve(self):
        if self.wanted is None or self.writing:
            return
        now = time.monotonic()
        # The next frame, in order (PiTV's vertical blank is the clock); only
        # when many are late are some left out, to catch up with the sound
        frame = None
        while self.frames and self.frames[0][0] <= now:
            due = sum(1 for f in self.frames if f[0] <= now)
            _, hold, frame = self.frames.popleft()
            self.served += 1
            if due <= MAX_LAG:
                break
            self.stats.skipped += 1
        if frame is None:
            if not self.player and not self.paused:
                self.wanted = None
                self.send(b'N')
            return
        self.colours = frame[:COLOURS * 2] + bytes([hold])
        # Only ever the buffer PiTV named, and only as much as it allocated
        self.service.write_mem(self, self.buffers[self.wanted], frame[COLOURS * 2:])
        self.writing = True
        self.stats.writing()

    def end_item(self):
        # Never while a frame is being written: PiTV frees its buffers when
        # it hears of the end
        if self.writing:
            self.ending = True
        else:
            self.item = None
            self.paused = False
            self.wanted = None
            self.send(b'E')

    def written(self):
        self.stats.written()
        self.writing = False
        self.wanted = None
        self.shown += 1
        self.send(b'S', self.colours)
        if self.ending:
            self.ending = False
            self.send(b'E')

    def timeout(self):
        """Frames waiting for their time"""
        if self.wanted is not None and self.frames:
            self.serve()

    def close(self):
        self.stop()
        logger.info('PiTV disconnected after %d frames', self.shown)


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

    def stop_all(self, signum=None, frame=None):
        # a314d stops services with SIGTERM: ffmpeg and pitvham go too
        for s in list(self.sessions.values()):
            s.stop()
        raise SystemExit(0)

    def run(self):
        signal.signal(signal.SIGTERM, self.stop_all)
        logger.info('pitv service is running')
        while True:
            # Without sound, frames are taken only as PiTV asks for them:
            # ffmpeg waits
            players = [s for s in self.sessions.values() if s.player and
                       (s.sound or len(s.frames) < AHEAD)]
            fds = [self.a314d] + [s.player.ham.stdout for s in players]
            waiting = any(s.wanted is not None and s.frames for s in self.sessions.values())
            readable, _, _ = select.select(fds, [], [], 0.01 if waiting else 5.0)
            for fd in readable:
                if fd is self.a314d:
                    self.handle_drv()
                else:
                    for s in players:
                        if s.player and s.player.ham.stdout is fd:
                            s.read_frames()
            for s in list(self.sessions.values()):
                s.timeout()


if __name__ == '__main__':
    Service().run()
