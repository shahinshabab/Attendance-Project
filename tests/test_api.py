import json
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone

import pytest
from fastapi.testclient import TestClient

from backend.app import create_app

ADMIN = 'admin-test-key-' + 'a' * 24
DEVICE = 'device-test-key-' + 'b' * 24
HEADERS = {'X-API-Key': ADMIN}
DEVICE_HEADERS = {'X-API-Key': DEVICE}


@pytest.fixture
def client(tmp_path):
    return TestClient(create_app(tmp_path / 'test.sqlite3', ADMIN, {'office-01': DEVICE}))


def event(**changes):
    result = dict(event_id='event-00000001', device_id='office-01', template_id=1,
                  action='IN', occurred_at='2026-01-01T23:00:00Z', confidence=120, uptime_ms=2345)
    result.update(changes)
    return result


def assign(client):
    assert client.post('/api/employees', headers=HEADERS, json={'code': 'E001', 'name': 'Test Staff'}).status_code == 200
    assert client.post('/api/bindings', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1, 'employee_code': 'E001'}).status_code == 200


def test_auth_separates_device_and_admin(client):
    assert client.get('/health').status_code == 200
    assert client.get('/api/attendance').status_code == 401
    assert client.get('/api/employees', headers=DEVICE_HEADERS).status_code == 401
    assert client.post('/api/events', headers=HEADERS, json=event()).status_code == 401
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event(device_id='other')).status_code == 401


def test_retries_are_idempotent_and_conflicts_do_not_overwrite(client):
    assign(client)
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event()).json()['status'] == 'recorded'
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event()).json()['status'] == 'duplicate'
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event(action='OUT')).status_code == 409
    rows = client.get('/api/attendance', headers=HEADERS).json()
    assert len(rows) == 1 and rows[0]['employee_code'] == 'E001'
    assert rows[0]['action'] == 'IN'


def test_concurrent_retry_stores_one_event(client):
    with ThreadPoolExecutor(max_workers=4) as pool:
        statuses = list(pool.map(lambda _: client.post('/api/events', headers=DEVICE_HEADERS, json=event()).status_code, range(8)))
    assert statuses == [200] * 8
    assert len(client.get('/api/attendance', headers=HEADERS).json()) == 1


def test_office_date_and_unknown_clock(client):
    client.post('/api/events', headers=DEVICE_HEADERS, json=event())
    rows = client.get('/api/attendance?day=2026-01-02', headers=HEADERS).json()
    assert len(rows) == 1 and rows[0]['local_time'].startswith('2026-01-02T04:30')
    assert client.get('/api/attendance?day=2026-01-01', headers=HEADERS).json() == []
    response = client.post('/api/events', headers=DEVICE_HEADERS, json=event(event_id='event-00000002', occurred_at=None))
    assert response.json()['status'] == 'unmapped'
    rows = client.get('/api/attendance', headers=HEADERS).json()
    assert any(r['time_source'] == 'received_only' and r['occurred_at'] is None for r in rows)
    assert client.get('/api/attendance?day=bad', headers=HEADERS).status_code == 422


def test_rejects_bad_or_future_clock(client):
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event(occurred_at='2026-01-01T12:00:00')).status_code == 422
    future = (datetime.now(timezone.utc) + timedelta(days=1)).isoformat()
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event(occurred_at=future)).status_code == 422


def test_slot_cannot_silently_change_employee(client):
    assign(client)
    client.post('/api/employees', headers=HEADERS, json={'code': 'E002', 'name': 'Other Staff'})
    r = client.post('/api/bindings', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1, 'employee_code': 'E002'})
    assert r.status_code == 409


def test_export_escapes_spreadsheet_formulas(client):
    assign(client)
    client.post('/api/employees', headers=HEADERS, json={'code': 'E001', 'name': '=1+1'})
    client.post('/api/events', headers=DEVICE_HEADERS, json=event())
    response = client.get('/api/export.csv', headers=HEADERS)
    assert response.status_code == 200 and "'=1+1" in response.text


def test_unmapped_history_is_not_reassigned_by_later_binding(client):
    client.post('/api/events', headers=DEVICE_HEADERS, json=event())
    assign(client)
    assert client.get('/api/attendance', headers=HEADERS).json()[0]['employee_code'] is None


def sync(client, **changes):
    report = dict(device_id='office-01', network='fallback', wifi_version=0)
    report.update(changes)
    response = client.post('/api/device/sync', headers=DEVICE_HEADERS, json=report)
    assert response.status_code == 200
    return response.json()


def test_wifi_is_pushed_until_device_applies_version(client):
    assert 'wifi' not in sync(client)
    assert client.put('/api/devices/office-01/wifi', headers=HEADERS, json={'ssid': 'Office', 'password': 'short'}).status_code == 422
    assert client.put('/api/devices/other/wifi', headers=HEADERS, json={'ssid': 'Office', 'password': 'password1'}).status_code == 400
    assert client.put('/api/devices/office-01/wifi', headers=DEVICE_HEADERS, json={'ssid': 'Office', 'password': 'password1'}).status_code == 401
    saved = client.put('/api/devices/office-01/wifi', headers=HEADERS, json={'ssid': 'Office', 'password': 'password1'}).json()
    assert saved == {'device_id': 'office-01', 'ssid': 'Office', 'version': 1}
    assert sync(client)['wifi'] == {'ssid': 'Office', 'password': 'password1', 'version': 1}
    assert 'wifi' not in sync(client, wifi_version=1, network='office')
    client.put('/api/devices/office-01/wifi', headers=HEADERS, json={'ssid': 'Office', 'password': 'password2'})
    assert sync(client, wifi_version=1)['wifi']['version'] == 2
    listed = client.get('/api/devices', headers=HEADERS).json()[0]
    assert listed['wifi']['version'] == 2 and 'password' not in listed['wifi']
    assert listed['report']['network'] == 'fallback' and listed['last_seen']


def test_sync_requires_device_key_and_reports_server_time(client):
    assert client.post('/api/device/sync', headers=HEADERS, json={'device_id': 'office-01'}).status_code == 401
    assert abs(sync(client)['server_time'] - datetime.now(timezone.utc).timestamp()) < 60


def test_server_requested_enrollment_binds_slot_on_success(client):
    client.post('/api/employees', headers=HEADERS, json={'code': 'E001', 'name': 'Test Staff'})
    assert client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'NOPE'}).status_code == 404
    job = client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).json()
    assert job['status'] == 'pending' and job['template_id'] == 1
    assert client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).status_code == 409
    command = sync(client)['command']
    assert command == {'id': job['id'], 'type': 'enroll', 'slot': 1, 'employee_code': 'E001', 'employee_name': 'Test Staff'}
    assert sync(client)['command']['id'] == job['id']  # re-sent until a result arrives
    result = {'device_id': 'office-01', 'success': True, 'message': 'Enrolled slot 1'}
    url = f"/api/device/enrollments/{job['id']}/result"
    assert client.post(url, headers=HEADERS, json=result).status_code == 401
    assert client.post(url, headers=DEVICE_HEADERS, json=result).json() == {'id': job['id'], 'status': 'enrolled'}
    assert client.post(url, headers=DEVICE_HEADERS, json=result).json()['status'] == 'enrolled'
    assert 'command' not in sync(client)
    assert client.get('/api/bindings', headers=HEADERS).json() == [{'device_id': 'office-01', 'template_id': 1, 'employee_code': 'E001'}]
    client.post('/api/events', headers=DEVICE_HEADERS, json=event())
    assert client.get('/api/attendance', headers=HEADERS).json()[0]['employee_code'] == 'E001'


def test_failed_or_cancelled_enrollment_never_reuses_slot(client):
    assign(client)  # slot 1 already bound manually
    first = client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).json()
    assert first['template_id'] == 2
    sync(client)
    client.post(f"/api/device/enrollments/{first['id']}/result", headers=DEVICE_HEADERS,
                json={'device_id': 'office-01', 'success': False, 'message': 'First capture failed'})
    second = client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).json()
    assert second['template_id'] == 3
    assert client.post(f"/api/enrollments/{second['id']}/cancel", headers=HEADERS).json()['status'] == 'cancelled'
    assert client.post(f"/api/enrollments/{second['id']}/cancel", headers=HEADERS).status_code == 409
    assert 'command' not in sync(client)
    late = client.post(f"/api/device/enrollments/{second['id']}/result", headers=DEVICE_HEADERS,
                       json={'device_id': 'office-01', 'success': True, 'message': 'Enrolled slot 3'})
    assert late.json()['status'] == 'cancelled'
    statuses = {e['id']: e for e in client.get('/api/enrollments', headers=HEADERS).json()}
    assert statuses[first['id']]['status'] == 'failed' and 'unassigned' in statuses[second['id']]['message']
    assert [b['template_id'] for b in client.get('/api/bindings', headers=HEADERS).json()] == [1]
    third = client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).json()
    assert third['template_id'] == 4


def test_inactive_employee_cannot_be_enrolled(client):
    client.post('/api/employees', headers=HEADERS, json={'code': 'E009', 'name': 'Former', 'active': False})
    assert client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E009'}).status_code == 409


@pytest.fixture
def panel(tmp_path):
    app_client = TestClient(create_app(tmp_path / 'panel.sqlite3', ADMIN, {'office-01': DEVICE}, live_seconds=1))
    assert app_client.put('/api/admin/credentials', headers=HEADERS, json={'username': 'panel-admin', 'password': 'test-pass-1'}).status_code == 200
    return app_client


def test_login_session_grants_admin_access_and_logout_revokes_it(panel):
    assert panel.get('/api/me').status_code == 401
    assert panel.post('/api/login', json={'username': 'panel-admin', 'password': 'wrong'}).status_code == 401
    assert panel.post('/api/login', json={'username': 'nobody', 'password': 'test-pass-1'}).status_code == 401
    response = panel.post('/api/login', json={'username': 'panel-admin', 'password': 'test-pass-1'})
    assert response.status_code == 200
    cookie = response.headers['set-cookie'].lower()
    assert 'httponly' in cookie and 'samesite=strict' in cookie
    assert panel.get('/api/me').json()['username'] == 'panel-admin'
    assert panel.post('/api/employees', json={'code': 'E001', 'name': 'Test Staff'}).status_code == 200
    assert panel.post('/api/employees', headers={'Origin': 'https://evil.example'}, json={'code': 'E002', 'name': 'X'}).status_code == 403
    panel.post('/api/logout')
    assert panel.get('/api/employees').status_code == 401


def test_password_change_needs_current_password_and_signs_out(panel):
    panel.post('/api/login', json={'username': 'panel-admin', 'password': 'test-pass-1'})
    bad = panel.put('/api/admin/credentials', json={'username': 'panel-admin', 'password': 'longer-pass', 'current_password': 'nope'})
    assert bad.status_code == 403
    assert panel.put('/api/admin/credentials', json={'username': 'panel-admin', 'password': 'short'}).status_code == 422
    good = panel.put('/api/admin/credentials', json={'username': 'panel-admin', 'password': 'longer-pass', 'current_password': 'test-pass-1'})
    assert good.status_code == 200
    assert panel.get('/api/me').status_code == 401
    assert panel.post('/api/login', json={'username': 'panel-admin', 'password': 'test-pass-1'}).status_code == 401
    assert panel.post('/api/login', json={'username': 'panel-admin', 'password': 'longer-pass'}).status_code == 200


def test_repeated_wrong_passwords_are_throttled(panel):
    for _ in range(5):
        assert panel.post('/api/login', json={'username': 'panel-admin', 'password': 'guess'}).status_code == 401
    assert panel.post('/api/login', json={'username': 'panel-admin', 'password': 'test-pass-1'}).status_code == 429


def test_live_stream_sends_new_attendance_and_status(panel):
    client_events = []
    assign(panel)
    panel.post('/api/events', headers=DEVICE_HEADERS, json=event())
    panel.post('/api/login', json={'username': 'panel-admin', 'password': 'test-pass-1'})
    with panel.stream('GET', '/api/live?after=0') as response:
        assert response.headers['content-type'].startswith('text/event-stream')
        body = ''.join(response.iter_text())
    for block in body.split('\n\n'):
        lines = dict(line.split(': ', 1) for line in block.splitlines() if ': ' in line)
        if 'event' in lines:
            client_events.append((lines['event'], json.loads(lines['data'])))
    kinds = [k for k, _ in client_events]
    assert kinds[0] == 'attendance' and 'status' in kinds
    assert client_events[0][1]['employee_code'] == 'E001' and client_events[0][1]['seq'] == 1
    with panel.stream('GET', '/api/live?after=1') as response:
        assert 'event: attendance' not in ''.join(response.iter_text())
    assert panel.get('/api/live').status_code == 200
    panel.post('/api/logout')
    assert panel.get('/api/live').status_code == 401


def test_server_decides_in_out_per_day_in_scan_time_order(client):
    assign(client)
    scan = lambda eid, when: client.post('/api/events', headers=DEVICE_HEADERS, json={
        'event_id': eid, 'device_id': 'office-01', 'template_id': 1, 'occurred_at': when, 'confidence': 90, 'uptime_ms': 1})
    # Arrive out of order (offline queue): the 18:00 scan is received before the 09:00 one.
    assert scan('auto-0002', '2026-11-03T12:30:00Z').json()['status'] == 'recorded'   # 18:00 IST
    assert scan('auto-0001', '2026-11-03T03:30:00Z').json()['status'] == 'recorded'   # 09:00 IST
    assert scan('auto-0003', '2026-11-04T03:31:00Z').status_code == 200                # next day 09:01
    rows = {r['event_id']: r['action'] for r in client.get('/api/attendance', headers=HEADERS).json()}
    assert rows == {'auto-0001': 'IN', 'auto-0002': 'OUT', 'auto-0003': 'IN'}
    csv_text = client.get('/api/export.csv?day=2026-11-03', headers=HEADERS).text
    assert 'auto-0001' in csv_text and ',IN,' in csv_text and ',OUT,' in csv_text


def test_scan_from_unassigned_slot_stays_unknown(client):
    client.post('/api/events', headers=DEVICE_HEADERS, json={
        'event_id': 'auto-0009', 'device_id': 'office-01', 'template_id': 7, 'occurred_at': '2026-11-03T03:30:00Z',
        'confidence': 90, 'uptime_ms': 1})
    assert client.get('/api/attendance', headers=HEADERS).json()[0]['action'] == 'SCAN'


def test_scanner_gets_slot_names_only_when_its_saved_list_is_stale(client):
    client.post('/api/employees', headers=HEADERS, json={'code': 'HVBL00161', 'name': 'Shabab'})
    client.post('/api/bindings', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1, 'employee_code': 'HVBL00161'})
    sync = lambda **extra: client.post('/api/device/sync', headers=DEVICE_HEADERS, json={'device_id': 'office-01', **extra}).json()
    assert 'roster' not in sync()  # older firmware never receives it
    first = sync(roster_version='')['roster']
    assert first['people'] == [[1, 'HVBL00161', 'Shabab', 1]]
    assert 'roster' not in sync(roster_version=first['version'])
    client.post('/api/employees', headers=HEADERS, json={'code': 'HVBL00161', 'name': 'Shabab P', 'active': False})
    changed = sync(roster_version=first['version'])['roster']
    assert changed['version'] != first['version'] and changed['people'] == [[1, 'HVBL00161', 'Shabab P', 0]]


def sync_command(client):
    return client.post('/api/device/sync', headers=DEVICE_HEADERS, json={'device_id': 'office-01'}).json().get('command')


def report(client, kind, command_id, success, message=''):
    path = f'/api/device/{kind}/{command_id}/result'
    return client.post(path, headers=DEVICE_HEADERS, json={'device_id': 'office-01', 'success': success, 'message': message})


def test_deleted_slot_is_freed_for_new_staff_and_history_stays_with_old_owner(client):
    assign(client)  # slot 1 -> E001
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=event()).status_code == 200
    client.post('/api/employees', headers=HEADERS, json={'code': 'E002', 'name': 'New Staff'})
    deletion = client.post('/api/slot-deletions', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1}).json()
    assert deletion['status'] == 'pending' and deletion['employee_code'] == 'E001'
    assert client.post('/api/slot-deletions', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1}).status_code == 409
    command = sync_command(client)
    assert command == {'id': deletion['id'], 'type': 'delete', 'slot': 1}
    assert client.get('/api/bindings', headers=HEADERS).json() != []  # kept until the scanner confirms
    assert report(client, 'slot-deletions', command['id'], True, 'Deleted slot 1').json()['status'] == 'deleted'
    assert client.get('/api/bindings', headers=HEADERS).json() == []
    assert client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E002'}).json()['template_id'] == 1
    enroll = sync_command(client)
    assert enroll['type'] == 'enroll' and enroll['slot'] == 1
    report(client, 'enrollments', enroll['id'], True, 'Enrolled slot 1')
    assert client.get('/api/bindings', headers=HEADERS).json() == [{'device_id': 'office-01', 'template_id': 1, 'employee_code': 'E002'}]
    rows = client.get('/api/attendance', headers=HEADERS).json()
    rows = rows['rows'] if isinstance(rows, dict) else rows
    assert [r['employee_code'] for r in rows] == ['E001']


def test_failed_deletion_keeps_assignment_and_slot_is_not_reused(client):
    assign(client)
    client.post('/api/slot-deletions', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1})
    command = sync_command(client)
    assert report(client, 'slot-deletions', command['id'], False, 'Sensor unavailable').json()['status'] == 'failed'
    assert len(client.get('/api/bindings', headers=HEADERS).json()) == 1
    client.post('/api/employees', headers=HEADERS, json={'code': 'E002', 'name': 'New Staff'})
    assert client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E002'}).json()['template_id'] == 2


def test_deletion_of_slot_being_enrolled_is_refused_and_commands_go_one_at_a_time(client):
    client.post('/api/employees', headers=HEADERS, json={'code': 'E001', 'name': 'Test Staff'})
    enrollment = client.post('/api/enrollments', headers=HEADERS, json={'device_id': 'office-01', 'employee_code': 'E001'}).json()
    assert client.post('/api/slot-deletions', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 1}).status_code == 409
    client.post('/api/slot-deletions', headers=HEADERS, json={'device_id': 'office-01', 'template_id': 9})
    assert sync_command(client)['type'] == 'enroll'  # the older command goes first, and is re-sent until reported
    assert sync_command(client)['id'] == enrollment['id']
    report(client, 'enrollments', enrollment['id'], True)
    assert sync_command(client) == {'id': 1, 'type': 'delete', 'slot': 9}


def test_database_from_before_slot_deletion_is_migrated(tmp_path):
    import sqlite3
    path = tmp_path / 'old.sqlite3'
    db = sqlite3.connect(path)
    db.executescript('''
        CREATE TABLE employees (code TEXT PRIMARY KEY, name TEXT NOT NULL, active INTEGER NOT NULL);
        CREATE TABLE enrollments (
          id INTEGER PRIMARY KEY AUTOINCREMENT, device_id TEXT NOT NULL, template_id INTEGER NOT NULL,
          employee_code TEXT NOT NULL REFERENCES employees(code), status TEXT NOT NULL,
          message TEXT NOT NULL DEFAULT '', created_at TEXT NOT NULL, updated_at TEXT NOT NULL,
          UNIQUE(device_id, template_id));
        INSERT INTO employees VALUES ('E001', 'Test Staff', 1);
        INSERT INTO enrollments VALUES (1, 'office-01', 1, 'E001', 'enrolled', 'ok', '2026-01-01T00:00:00+00:00', '2026-01-01T00:00:00+00:00');
    ''')
    db.commit(); db.close()
    migrated = TestClient(create_app(path, ADMIN, {'office-01': DEVICE}))
    assert [e['template_id'] for e in migrated.get('/api/enrollments', headers=HEADERS).json()] == [1]
    schema = sqlite3.connect(path).execute("SELECT sql FROM sqlite_master WHERE name='enrollments'").fetchone()[0]
    assert 'UNIQUE' not in schema


def test_missed_punch_joins_the_days_in_out_order_and_can_be_removed(client):
    assign(client)
    scan = event(event_id='auto-1800', action=None, occurred_at='2026-11-03T12:30:00Z')  # 18:00 IST, only real scan
    assert client.post('/api/events', headers=DEVICE_HEADERS, json=scan).json()['status'] == 'recorded'
    actions = lambda: {r['event_id']: r['action'] for r in client.get('/api/attendance?day=2026-11-03', headers=HEADERS).json()}
    assert actions() == {'auto-1800': 'IN'}  # forgot to punch in: the evening scan looks like IN
    body = {'employee_code': 'E001', 'day': '2026-11-03', 'time': '09:05', 'reason': 'Forgot to scan in'}
    assert client.post('/api/manual-punches', json=body).status_code == 401
    added = client.post('/api/manual-punches', headers=HEADERS, json=body)
    assert added.status_code == 200, added.text
    row = added.json()
    assert row['action'] == 'IN' and row['local_time'].startswith('2026-11-03T09:05')
    assert row['manual_reason'] == 'Forgot to scan in' and row['manual_by'] == 'API key'
    assert actions() == {row['event_id']: 'IN', 'auto-1800': 'OUT'}
    assert 'Forgot to scan in' in client.get('/api/export.csv?day=2026-11-03', headers=HEADERS).text
    assert client.post('/api/manual-punches', headers=HEADERS, json={**body, 'employee_code': 'NOPE'}).status_code == 404
    assert client.post('/api/manual-punches', headers=HEADERS, json={**body, 'reason': '  '}).status_code == 422
    assert client.post('/api/manual-punches', headers=HEADERS, json={**body, 'day': '2999-01-01'}).status_code == 422
    assert client.delete('/api/manual-punches/auto-1800', headers=HEADERS).status_code == 404  # scanner scans stay
    assert client.delete('/api/manual-punches/' + row['event_id'], headers=HEADERS).status_code == 200
    assert actions() == {'auto-1800': 'IN'}
