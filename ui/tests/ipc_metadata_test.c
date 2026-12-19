/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the private queue parser without opening device queues. */
#include <assert.h>
#include "../ipc.c"

#define SONG "{\"song\":\"{\\\"id\\\":21,\\\"pos_id\\\":2,\\\"song_name\\\":\\\"Example\\\"," \
    "\\\"song_duration_time\\\":96000,\\\"song_file_path\\\":\\\"/tmp/sdcard/02.m4a\\\"," \
    "\\\"song_sample_rate\\\":44100,\\\"song_encoding_rate\\\":32,\\\"song_bit_rate\\\":265," \
    "\\\"song_artist_name\\\":\\\"Artist\\\",\\\"song_album_name\\\":\\\"Album\\\",\\\"song_style_name\\\":\\\"Rock\\\"," \
    "\\\"song_track\\\":2,\\\"song_channel\\\":2,\\\"is_sacd\\\":false,\\\"is_cue\\\":false," \
    "\\\"is_dsd\\\":false,\\\"is_m3u\\\":false,\\\"m3u_file_path\\\":\\\"(null)\\\""
#define STATUS "}\",\"love\":false,\"playerflag\":7,\"playing_num\":\"2/24\",\"work_mode\":\"LOCAL\",\"state\":0}"
#define LEGACY "}\",\"love\":false,\"playerflag\":7,\"state\":0,\"playing_num\":\"2/24\",\"work_mode\":\"LOCAL\"}"

static int report(const char *json, int version){
    return parse_a2(json, (int)strlen(json), version);
}

int main(void){
    track_state_t s;
    assert(report(SONG STATUS, 273));
    ipc_get_state(&s);
    assert(s.have_track && s.player_confirmed && s.song_id_raw==21 && s.pos_id==2);
    assert(!strcmp(s.title,"Example") && !strcmp(s.artist,"Artist") && !strcmp(s.album,"Album"));
    assert(!strcmp(s.path,"/tmp/sdcard/02.m4a") && !strcmp(s.playing_num,"2/24"));
    assert(s.duration_ms==96000 && s.sample_rate==44100);
    parse_frame("a103001000009858",16);
    assert(report(SONG ",\\\"dir_pos\\\":0" LEGACY,273));
    ipc_get_state(&s);
    assert(s.position_ms==39000 && s.pos_seq>s.path_seq);
    assert(!report(SONG ",\\\"song_file_path\\\":\\\"/other\\\"" STATUS,273));
    assert(!report(SONG "}\",\"state\":1,\"state\":0}",273));
    assert(!report(SONG "}\",\"state\":0",273));
    ipc_get_state(&s);
    assert(s.have_track && !strcmp(s.path,"/tmp/sdcard/02.m4a") && s.position_ms==39000);
    assert(report("{\"song\":\"{\\\"id\\\":22,\\\"song_name\\\":\\\"A\\\\\\\"B\\\","
                  "\\\"song_file_path\\\":\\\"/tmp/sdcard/03.flac\\\"}\",\"state\":0}",273));
    ipc_get_state(&s);
    assert(!strcmp(s.title,"A\"B") && s.position_ms==0 && s.duration_ms==0);
    assert(report("{\"song\":\"{\\\"song_file_path\\\":\\\"(null)\\\"}\",\"state\":2}",273));
    ipc_get_state(&s);
    assert(!s.have_track && !s.path[0]);
    assert(report(SONG LEGACY,257));
    ipc_get_state(&s);
    assert(s.have_track && !strcmp(s.title,"Example"));
    assert(!report(SONG STATUS,257));
    assert(report("{\"song\":\"{}\",\"state\":2}",273));
    ipc_get_state(&s);
    assert(!s.have_track);
    puts("IPC metadata: PASS");
    return 0;
}
