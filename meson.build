# b_lundef=false: --no-undefined конфликтует с ASan-рантаймом Clang;
# для исполняемых файлов неопределённые символы и так ошибка линковки.
project('sway-mstack', 'c',
  version: '2.3.0',
  meson_version: '>=1.3.0',
  default_options: [
    'c_std=c2x',
    'buildtype=release',
    'warning_level=3',
    'b_lto=true',
    'b_lundef=false',
  ],
)

cc = meson.get_compiler('c')

# C23 constexpr появился только в Clang 19, а stdckdint.h — в GCC 14.
# Без явной проверки старый компилятор выдаёт поток невнятных ошибок.
if cc.get_id() == 'clang' and cc.version().version_compare('<19')
  error('Нужен Clang >= 19 (найден ' + cc.version() + '): в более старых нет C23 constexpr')
elif cc.get_id() == 'gcc' and cc.version().version_compare('<14')
  error('Нужен GCC >= 14 (найден ' + cc.version() + '): в более старых нет stdckdint.h')
endif

json_c = dependency('json-c', required: true)

# Тюнинг под хост сборки (Zen4). Для переносимого бинарника: -Dnative=false
native = get_option('native')
optimized = get_option('buildtype') != 'debug'

# Диагностика — во всех конфигурациях. -Wall/-Wextra/-Wpedantic уже
# добавляет warning_level=3.
add_project_arguments(
  cc.get_supported_arguments([
    '-Wconversion',
    '-Wshadow',
    '-Wundef',
    '-Wformat=2',
    '-Werror=format-security',
    '-Wstrict-prototypes',
    '-Wold-style-definition',
  ]),
  language: 'c',
)

# Харденинг — дёшево, нужен не только в Release.
add_project_arguments(
  cc.get_supported_arguments([
    '-fstack-protector-strong',
    '-fstack-clash-protection',
    '-fcf-protection',
  ]),
  language: 'c',
)

if optimized
  add_project_arguments(
    cc.get_supported_arguments([
      '-pipe',
      '-fno-plt',
      '-fno-semantic-interposition',
      '-ffunction-sections',
      '-fdata-sections',
    ]),
    language: 'c',
  )
  if native
    add_project_arguments(cc.get_supported_arguments(['-march=native']), language: 'c')
  endif
  add_project_arguments('-D_FORTIFY_SOURCE=3', language: 'c')
else
  add_project_arguments(
    cc.get_supported_arguments([
      '-g3',
      '-fno-omit-frame-pointer',
      '-mno-omit-leaf-frame-pointer',
    ]),
    language: 'c',
  )
endif

add_project_link_arguments(
  cc.get_supported_link_arguments([
    '-Wl,-z,relro',
    '-Wl,-z,now',
    '-Wl,--as-needed',
  ]),
  language: 'c',
)

if optimized
  add_project_link_arguments(
    cc.get_supported_link_arguments([
      '-Wl,-O1',
      '-Wl,--gc-sections',
      '-Wl,-z,pack-relative-relocs',
    ]),
    language: 'c',
  )
endif

if cc.get_id() == 'clang'
  # lld — в зависимостях проекта.
  add_project_link_arguments('-fuse-ld=lld', language: 'c')
  if optimized
    add_project_link_arguments('-Wl,--icf=all', language: 'c')
  endif
endif

# Демон — один translation unit: main.c включает sms.h и фрагменты
# parts/*.inc, поэтому компилируется только main.c.
sway_mstack = executable('sway-mstack', 'src/main.c',
  dependencies: json_c,
  install: true,
)

# Совместимость со старым именем из 2.0.x. Ссылка создаётся в том же
# каталоге, что и бинарник, и учитывает --prefix и DESTDIR.
install_symlink('sway-master-stack',
  pointing_to: 'sway-mstack',
  install_dir: get_option('bindir'),
)

install_data(
  ['README.md', 'README_ru.md', 'CHANGELOG.md', 'LICENSE',
   'ARCHITECTURE_ru.md', 'ARCHITECTURE_en.md', 'SPEC.md', 'SPEC_ru.md'],
  install_dir: get_option('datadir') / 'doc' / meson.project_name(),
)

# ── Тесты ──
# Unit-тесты включают src/main.c целиком (демон — один translation unit;
# main.c подтягивает sms.h и parts/*.inc), поэтому таргет собирает только
# тестовый файл. E2E-сценарии живут в tests/e2e и запускаются отдельно.
if get_option('tests')
  sms_unit = executable('sms_unit', 'tests/unit/test_main.c',
    dependencies: json_c,
    install: false,
    # Включённые main.c и parts/*.inc содержат функции, которые тесты не
    # вызывают; тестовый код намеренно делает явные приведения типов.
    c_args: [
      '-Wno-unused-function',
      '-Wno-unused-variable',
      '-Wno-conversion',
    ],
  )
  test('unit', sms_unit,
    suite: 'unit',
    timeout: 30,
  )
endif

# E2E поднимает настоящий headless Sway: включается явно, чтобы обычная
# сборка не требовала sway/foot/jq.
if get_option('e2e')
  e2e_runner = find_program('tests/e2e/run.sh')
  test('e2e', e2e_runner,
    args: ['--binary', sway_mstack],
    suite: 'e2e',
    timeout: 900,
    is_parallel: false,
  )
endif
