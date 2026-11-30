#!/usr/bin/env python3
"""Extracts the audio from the FMOD banks (music.bank, sfx.bank) and prepares it for the console.

Usage: python3 -I tools/audio.py <Content folder> <data folder> [--3ds]

  - vgmstream-cli dumps each sample to WAV,
  - Dreamcast (default): ffmpeg re-encodes it as Yamaha ADPCM WAV (.wav), which the AICA plays
    and decodes by itself: music stereo 32 kHz (streamed), effects and voices mono 22.05 kHz
    (anything longer than an AICA channel's 65534 samples gets streamed by the game)
  - --3ds: oggenc re-compresses it to Ogg Vorbis (.ogg; the 3DS decodes it with Tremor)
  - <data>/audio/events.txt lists which samples play for each game event.

The FMOD Studio project is not public, so the event -> samples mapping is built here
from the names (Source/Audio/Events.cs and the bank's sample names).
"""
import os
import re
import struct
import subprocess
import sys
import wave

VGM = os.environ.get('VGMSTREAM', 'vgmstream-cli')
OGGENC = 'oggenc'
FFMPEG = 'ffmpeg'
DC = True        # False with --3ds

# music: event name -> (bank sample, loops)
MUSIC = {
    'mus_lvl1': 'Celeste_Fragments_of_the_Mountain_v2',
    'mus_lvl1_bside': 'Celeste_64_-_Cassette_Jam_v1',
    'mus_title': 'Celeste_Fragments_-_Title_Screen',
    'mus_lvl1_baddy': 'Celeste_64_-_Inner_Goth',
}

# sound effects: Sfx constant (Events.cs) -> (loop, volume, [samples; one is picked at random])
EVENTS = {
    'ui_pause': (0, 1.0, ['sfx_pause_v2']),
    'ui_unpause': (0, 1.0, ['sfx_unpause_v2']),
    'ui_move': (0, 1.0, ['ui_main_roll_up']),
    'ui_select': (0, 1.0, ['ui_pausemenu_select']),
    'ui_npc_popup': (0, 1.0, ['ui_npc_popup']),
    'ui_dialog_advance': (0, 1.0, ['ui_dialog_advance']),
    'ui_spotlight_in': (0, 1.0, ['game_gen_spotlight_intro_in']),
    'ui_spotlight_out': (0, 1.0, ['game_gen_spotlight_outro_in']),
    'main_menu_first_input': (0, 1.0, ['ui_main_gameboot']),
    'main_menu_postcard_flip': (0, 1.0, ['ui_main_postcard_flip']),
    'main_menu_postcard_flip_back': (0, 1.0, ['ui_main_postcard_flip_back']),
    'main_menu_start_game': (0, 1.0, ['ui_main_startgame']),
    'main_menu_toggle_on': (0, 1.0, ['ui_main_toggle_on']),
    'main_menu_toggle_off': (0, 1.0, ['ui_main_toggle_off']),
    'main_menu_roll_up': (0, 1.0, ['ui_main_roll_up']),
    'main_menu_roll_down': (0, 1.0, ['ui_main_roll_down']),
    'main_menu_restart_confirm_popup': (0, 1.0, ['ui_main_restart_confirm_popup']),
    'main_menu_restart_cancel': (0, 1.0, ['ui_main_restart_cancel']),
    'amb_mountain': (1, 0.8, ['env_amb_01_main']),
    'sfx_jump': (0, 1.0, ['char_mad_jump']),
    'sfx_jump_wall': (0, 1.0, ['char_mad_jump_wall_left']),
    'sfx_jump_assisted': (0, 1.0, ['char_mad_jump_assisted']),
    'sfx_jump_superslide': (0, 1.0, ['char_mad_jump_superslide']),
    'sfx_jump_skid': (0, 1.0, ['char_mad_skid_jump']),
    'sfx_land': (0, 1.0, ['char_mad_land_03_books_03']),
    'sfx_grab': (0, 1.0, ['char_mad_grab_03_books_02']),
    'sfx_skid': (0, 1.0, ['char_mad_skid', 'char_mad_skid_v2', 'char_mad_skid_v3']),
    'sfx_let_go': (0, 1.0, ['char_mad_grab_letgo_01']),
    'sfx_climb_ledge': (0, 1.0, ['char_mad_climb_ledge_02']),
    'sfx_wall_slide': (1, 1.0, ['char_mad_wallslide_general']),
    'sfx_handhold': (0, 1.0, ['char_mad_handhold_03_books_02']),
    'sfx_dash_red': (0, 1.0, ['char_mad_dash_red_left']),
    'sfx_dash_pink': (0, 1.0, ['char_mad_dash_pink_left']),
    'sfx_death': (0, 1.0, ['char_mad_death_v2']),
    'sfx_revive': (0, 1.0, ['char_mad_revive']),
    'sfx_bubble_in': (0, 1.0, ['sfx_bubble_in']),
    'sfx_bubble_loop': (1, 1.0, ['sfx_bubble_loop_alt']),
    'sfx_bubble_out': (0, 1.0, ['sfx_bubble_out']),
    'sfx_glassbreak': (0, 1.0, ['sfx_glassbreak']),
    'sfx_secret': (0, 1.0, ['game_gen_secret_revealed']),
    'sfx_feather_get': (0, 1.0, ['game_06_feather_get']),
    'sfx_feather_renew': (0, 1.0, ['game_06_feather_renew']),
    'sfx_feather_reappear': (0, 1.0, ['game_06_feather_reappear']),
    'sfx_feather_state_active_loop': (1, 1.0, ['game_06_feather_state_fast_loop']),
    'sfx_feather_state_end_warning': (0, 1.0, ['game_06_feather_state_warning']),
    'sfx_feather_state_end': (0, 1.0, ['game_06_feather_state_end']),
    'sfx_feather_state_bump_wall': (0, 1.0, ['game_06_feather_state_bump_0%d' % i for i in range(1, 6)]),
    'sfx_breakable_wall_dirt': (0, 1.0, ['game_gen_wallbreak_dirt']),
    'sfx_breakable_wall_wood': (0, 1.0, ['game_gen_wallbreak_wood']),
    'sfx_touch_switch_any': (0, 1.0, ['game_gen_touchswitch_any']),
    'sfx_touch_switch_last': (0, 1.0, ['game_gen_touchswitch_last_2d']),
    'sfx_touch_switch_gate_open_move': (0, 1.0, ['game_gen_touchswitch_gate_open']),
    'sfx_touch_switch_gate_finish': (0, 1.0, ['game_gen_touchswitch_gate_finish']),
    'sfx_cassette_enter': (0, 1.0, ['sfx_cassette_enter']),
    'sfx_cassette_exit': (0, 1.0, ['sfx_cassette_exit']),
    'sfx_dashcrystal': (0, 1.0, ['game_gen_diamond_touch_01']),
    'sfx_dashcrystal_return': (0, 1.0, ['game_gen_diamond_return_01']),
    'sfx_dashcrystal_double': (0, 1.0, ['game_10_pinkdiamond_touch_01']),
    'sfx_dashcrystal_double_return': (0, 1.0, ['game_10_pinkdiamond_return_01']),
    'sfx_fallingblock_shake': (0, 1.0, ['game_01_fallingblock_ice_shake_01']),
    'sfx_fallingblock_fall': (0, 1.0, ['game_00_fallingblock_prologue_release']),
    'sfx_fallingblock_land': (0, 1.0, ['game_01_fallingblock_ice_impact_01']),
    'sfx_springboard': (0, 1.0, ['game_gen_spring']),
    'sfx_zipmover_start': (0, 1.0, ['game_01_zipmover_a_touch_01']),
    'sfx_zipmover_stop': (0, 1.0, ['game_01_zipmover_b_impact_01']),
    'sfx_zipmover_retract_start': (0, 1.0, ['game_01_zipmover_c_return_0%d' % i for i in range(1, 4)]),
    'sfx_zipmover_retract_stop': (0, 1.0, ['game_01_zipmover_d_reset_01']),
    'sfx_readsign_in': (0, 1.0, ['ui_game_textbox_other_in']),
    'sfx_readsign_out': (0, 1.0, ['ui_game_textbox_other_out']),
    'sfx_collect_strawb': (0, 1.0, ['strawb_get_v2']),
    'sfx_collect_strawb_bside': (0, 1.0, ['Celeste_64_-_Cassette_Strawb_GET']),
    'sfx_berry_appear': (0, 1.0, ['strawb_alt_transient']),
    'sfx_checkpoint': (0, 1.0, ['flag_finish']),
    'sfx_car_up': (0, 1.0, ['game_00_car_up_0%d' % i for i in range(1, 6)]),
    'sfx_car_down': (0, 1.0, ['game_00_car_down_0%d' % i for i in range(1, 6)]),
}


def streams(bank):
    """[(index, name)] of the bank's samples."""
    out = subprocess.run([VGM, '-m', bank], capture_output=True, text=True).stdout
    count = int(re.search(r'stream count: (\d+)', out).group(1))
    result = []
    for i in range(1, count + 1):
        info = subprocess.run([VGM, '-m', '-s', str(i), bank], capture_output=True, text=True).stdout
        result.append((i, re.search(r'stream name: (.*)', info).group(1).strip()))
    return result


AICA_MAX_SAMPLES = 65534   # an AICA channel plays at most this many samples (16-bit loop end)
MIN_FIT_RATE = 11025       # below this, a long effect sounds too dull: it gets streamed instead


def encode(bank, index, out_base, work, rate, quality, downmix=False, stereo=False, fit=False):
    """out_base without extension; returns the file written.
    fit (Dreamcast, mono): a one-shot effect slightly too long for an AICA channel at `rate` gets a lower
    rate so that it fits (played from sound RAM instead of being streamed)."""
    wav = os.path.join(work, 'tmp.wav')
    subprocess.run([VGM, '-s', str(index), '-o', wav, bank], check=True, capture_output=True)
    if DC and fit and not stereo:
        with wave.open(wav) as w:
            seconds = w.getnframes() / w.getframerate()
        if seconds * rate > AICA_MAX_SAMPLES:
            # ffmpeg pads the ADPCM to whole blocks: leave room for that
            fitted = int((AICA_MAX_SAMPLES - 4096) / seconds)
            if fitted >= MIN_FIT_RATE:
                rate = fitted
    if DC:
        out = out_base + '.wav'
        channels = '2' if stereo else '1'
        subprocess.run([FFMPEG, '-v', 'error', '-y', '-i', wav, '-ac', channels, '-ar', str(rate),
                        '-c:a', 'adpcm_yamaha', out], check=True)
        return out
    out = out_base + '.ogg'
    cmd = [OGGENC, '-Q', '-q', str(quality), '--resample', str(rate), '-o', out, wav]
    if downmix:
        cmd.insert(1, '--downmix')
    subprocess.run(cmd, check=True, stderr=subprocess.DEVNULL)   # warns when downmixing something that is already mono
    return out


def to_stream(wav_path, out_path):
    """Dreamcast music: the WAV's ADPCM data behind a one-sector header, so that the game can read it
    from sector boundaries straight into aligned memory (the CD driver's multi-sector DMA path).
    Header (2048 bytes): 'C64S', rate, channels, data bytes (u32 each), zeros.
    The data is padded to a multiple of 32 bytes (ADPCM zeros: silence)."""
    b = open(wav_path, 'rb').read()
    pos, rate, channels, data = 12, 0, 0, None
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack_from('<I', b, pos + 4)[0]
        if cid == b'fmt ':
            channels, rate = struct.unpack_from('<HI', b, pos + 10)
        elif cid == b'data':
            data = b[pos + 8:pos + 8 + size]
            break
        pos += 8 + size + (size & 1)
    data += b'\0' * (-len(data) % 32)
    header = struct.pack('<4sIII', b'C64S', rate, channels, len(data)).ljust(2048, b'\0')
    with open(out_path, 'wb') as f:
        f.write(header + data)
    os.remove(wav_path)


def safe(name):
    return re.sub(r'[^A-Za-z0-9_.-]', '_', name)


def main():
    global DC
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    DC = '--3ds' not in sys.argv
    content, romfs = args[0], args[1]
    audio = os.path.join(content, 'Audio')
    work = os.path.join(os.path.dirname(os.path.abspath(romfs)), 'build', 'audio')
    os.makedirs(work, exist_ok=True)
    out_music = os.path.join(romfs, 'audio', 'music')
    out_sfx = os.path.join(romfs, 'audio', 'sfx')
    os.makedirs(out_music, exist_ok=True)
    os.makedirs(out_sfx, exist_ok=True)

    music_bank = os.path.join(audio, 'music.bank')
    by_name = {n: i for i, n in streams(music_bank)}
    for event, sample in MUSIC.items():
        out = encode(music_bank, by_name[sample], os.path.join(out_music, event), work, 32000, 3, stereo=True)
        if DC:
            to_stream(out, os.path.join(out_music, event + '.adp'))

    sfx_bank = os.path.join(audio, 'sfx.bank')
    sfx = streams(sfx_bank)
    by_name = {}
    for i, n in sfx:
        by_name.setdefault(n, i)
    needed = {s for _, _, samples in EVENTS.values() for s in samples}
    # dialog voices (Language.Line.Voice -> event:/sfx/ui/dialog/<voice>): their samples have the same names
    voices = [n for n in by_name if re.match(r'(granny|theo|baddy)\d_\d+_|vo_sign_', n)]
    needed |= set(voices)
    missing = sorted(s for s in needed if s not in by_name)
    in_sound_ram = 0
    # effects that play once (not loops, not voices): may be resampled to fit an AICA channel
    one_shots = {smp for loop, _, samples in EVENTS.values() if not loop for smp in samples}
    for name in sorted(needed - set(missing)):
        # long ambience stays stereo; everything else goes mono to save memory and CPU
        stereo = name in ('env_amb_01_main',)
        out = encode(sfx_bank, by_name[name], os.path.join(out_sfx, safe(name)), work, 22050, 2,
                     downmix=not stereo, stereo=stereo, fit=name in one_shots)
        if DC and not stereo and name not in voices:
            # what the game loads into the AICA's 2 MB (ADPCM: 2 samples per byte)
            data = os.path.getsize(out) - 60
            if data * 2 <= 65534:
                in_sound_ram += data

    with open(os.path.join(romfs, 'audio', 'events.txt'), 'w') as f:
        for event, (loop, volume, samples) in EVENTS.items():
            ok = [safe(s) for s in samples if s in by_name]
            if ok:
                f.write(f'{event}|{loop}|{volume}|{",".join(ok)}\n')

    size = sum(os.path.getsize(os.path.join(d, x)) for d, _, fs in os.walk(os.path.join(romfs, 'audio')) for x in fs)
    print(f'audio: {len(MUSIC)} tracks, {len(needed) - len(missing)} sfx/voices, {size / 1024 / 1024:.1f} MB')
    if DC:
        print(f'  effects in sound RAM: {in_sound_ram / 1024:.0f} KB (of ~1.6 MB free on the AICA)')
    if missing:
        print('  no sample:', ', '.join(missing))


if __name__ == '__main__':
    main()
