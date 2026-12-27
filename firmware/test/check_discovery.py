#!/usr/bin/env python3
"""Validate the MQTT discovery messages that test_firmware dumps: JSON, sizes, unique ids, relative topics, availability,
clean-up messages, and the entity ids a named device gets."""
import json, re, sys

def slug(s): return re.sub(r'[^a-z0-9]+', '_', s.lower()).strip('_')

def check(path, devname):
    rows = [l.rstrip('\n').split('\t') for l in open(path)]
    topics = [r[0] for r in rows]
    assert len(set(topics)) == len(topics), 'duplicate topics'
    ids, uids, biggest, cleanups = [], [], 0, 0
    for topic, n, payload in rows:
        if payload == '':                                           # a clean-up message: empty payload removes the entity
            assert n == '1'; cleanups += 1; continue
        d = json.loads(payload); assert int(n) == len(payload)
        packet = 2 + len(topic) + len(payload) + 5; biggest = max(biggest, packet)
        assert packet <= 768, (topic, packet)                       # PubSubClient buffer
        assert d['dev']['ids'] == ['esp-wifi2bt-d3e2f1'] and d['dev']['name'] == devname
        assert d['dev']['cns'] == [['mac', 'a6:b5:c4:d3:e2:f1']]
        assert d['uniq_id'].startswith('esp-wifi2bt-d3e2f1_'); uids.append(d['uniq_id'])
        for k, v in d.items():
            if k.endswith('_t') and isinstance(v, str) and k != 'dev_cla': assert v.startswith('~/'), (topic, k, v)
        if d['uniq_id'].endswith('_online'): assert 'avty_t' not in d
        else: assert d['avty_t'] == '~/status'
        comp = topic.split('/')[1]
        if comp == 'button': assert 'cmd_t' in d and 'pl_prs' in d
        if comp == 'number': assert (d['min'], d['max']) == (0, 100) and 'cmd_tpl' in d
        if comp == 'event': assert d['stat_t'] == '~/remote_event' and 'next' in d['event_types']
        ids.append(comp + '.' + slug(devname + ' ' + d['name']))
    assert len(set(uids)) == len(uids) and len(set(ids)) == len(ids)
    assert not any(u.endswith('_audio') for u in uids), 'the audio sensor must not be announced'
    print(f'{path}: {len(rows) - cleanups} entities and {cleanups} clean-ups ok, largest packet {biggest} of 768, device "{devname}"')
    return ids

check(sys.argv[2], 'Audio Streamer d3e2f1')
ids = check(sys.argv[1], 'Living room')
for want in ('number.living_room_volume', 'sensor.living_room_bluetooth', 'button.living_room_restart_esp',
             'button.living_room_open_setup_portal', 'event.living_room_remote'):
    assert want in ids, (want, ids)
print('entity ids for a device called "Living room" ok')
