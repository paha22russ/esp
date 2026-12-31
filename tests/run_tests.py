from pathlib import Path
import subprocess
import tempfile
import os

cxx = [os.environ.get("CXX", "g++")]
if Path(cxx[0]).stem == "zig":
    cxx.append("c++")


root = Path(__file__).resolve().parents[1]
source = (root / 'src/main.cpp').read_text(encoding='utf-8')
cases = [
    ('encoder_rotation_test', 'void handleEncoderRotation() {', '// Обработка кнопки энкодера'),
    ('ignition_test', 'void checkIgnitionProgress(unsigned long now) {', '// Настройка NTP клиента'),
    ('encoder_decoder_test', 'void IRAM_ATTR encoderISR()', '// Обновление дисплея OLED'),
    ('encoder_button_test', 'void handleEncoderButton()', '// Главная функция обработки энкодера'),
]
with tempfile.TemporaryDirectory() as folder:
    frost = source[source.index('bool outdoorForcesPumps() {'):source.index('// Same sensor as')]
    frost += source[source.index('void processPumpStagger(unsigned long now) {'):source.index('// Функция синхронизации состояния реле')]
    cpp = Path(folder) / 'frost.cpp'
    exe = Path(folder) / 'frost.exe'
    harness = (root / 'tests/frost_test.cpp.in').read_text(encoding='utf-8')
    cpp.write_text(harness.replace('// PRODUCTION_FUNCTION', frost), encoding='utf-8')
    subprocess.run([*cxx, '-std=c++14', str(cpp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('Frost override, stagger, manual control, missing and stale sensor: PASS')
    for name, start, end in cases:
        a = source.index(start)
        function = source[a:source.index(end, a)]
        if name == 'ignition_test':
            function = ''.join(line + '\n' for line in source.splitlines()
                               if line.startswith(('const unsigned long IGNITION_TIMEOUT_', 'const float IGNITION_TEMP_INCREASE'))) + function
        harness = (root / 'tests' / (name + '.cpp.in')).read_text(encoding='utf-8')
        cpp = Path(folder) / (name + '.cpp')
        executable = Path(folder) / (name + '.exe')
        cpp.write_text(harness.replace('// PRODUCTION_FUNCTION', function), encoding='utf-8')
        subprocess.run([*cxx, '-std=c++14', '-I' + str(root / 'src'), str(cpp), '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
        print(name + ': PASS')
    subprocess.run([*cxx, '-std=c++14', '-c', str(root / 'tests/supply_guard_compile_test.cpp'),
                    '-o', str(Path(folder) / 'supply_guard.o')], check=True)
    print('supply guard compile-time assertions: PASS')
with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / 'ota_result_test.exe'
    subprocess.run([*cxx, '-std=c++14', str(root / 'tests/ota_result_test.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('OTA result/version policy: PASS')

with tempfile.TemporaryDirectory() as folder:
    a = source.index('bool saveAutoSettingsToEEPROM()')
    function = source[a:source.index('void saveMqttSettingsToEEPROM()', a)]
    harness = (root / 'tests/auto_settings_test.cpp.in').read_text(encoding='utf-8')
    cpp = Path(folder) / 'auto_settings_test.cpp'
    cpp.write_text(harness.replace('// PRODUCTION_FUNCTION', function), encoding='utf-8')
    exe = Path(folder) / 'auto_settings_test.exe'
    subprocess.run([*cxx, '-std=c++14', '-I' + str(root / '.pio/libdeps/esp32dev/ArduinoJson/src'), str(cpp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('Auto settings: failed write/readback, retry, reboot, debounce, rollover: PASS')

with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / 'settings_store_test.exe'
    subprocess.run([*cxx, '-std=c++14', '-I' + str(root / 'tests/storage_stubs'),
                    '-I' + str(root / '.pio/libdeps/esp32dev/ArduinoJson/src'),
                    str(root / 'tests/settings_store_test.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('Settings store: NVS unavailable, partial migration, torn/corrupt writes, reboot and recovery: PASS')

with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / 'event_journal_test.exe'
    subprocess.run([*cxx, '-std=c++14', str(root / 'tests/event_journal_test.cpp'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('Event journal: stuck reads, torn writes, CRC, rollover and recovery: PASS')

with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / 'temperature_filter_test.exe'
    subprocess.run([*cxx, '-std=c++14', str(root / 'tests/temperature_filter_test.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    print('DS18B20 startup, retry, real heating, channel isolation, invalid samples and rollover: PASS')
