project(
  'gnome-calendar',
               'c',
           version: '52.alpha',
           license: 'GPL3+',
     meson_version: '>= 1.4.0'
)


###########
# Version #
###########

calendar_version = meson.project_version()
version_array = calendar_version.split('.')
calendar_major_version = version_array[0]
calendar_minor_version = version_array[1]


#################
# Default paths #
#################

calendar_prefix = get_option('prefix')
calendar_bindir = calendar_prefix / get_option('bindir')
calendar_localedir = calendar_prefix / get_option('localedir')
calendar_datadir = calendar_prefix / get_option('datadir')
calendar_pkgdatadir = calendar_datadir / meson.project_name()
calendar_schemadir = calendar_datadir / 'glib-2.0' / 'schemas'


###########
# Options #
###########

if get_option('profile') == 'development'
  git = find_program('git', required: false)
  rev_txt = 'snapshot'
  if git.found()
    revision = run_command(git, '-C', meson.project_source_root(), 'rev-parse', '--short', 'HEAD', check: false)
    if revision.returncode() == 0
      rev_txt = revision.stdout().strip()
    endif
  endif
  profile = 'Devel'
  name_suffix = ' (Development)'
  rev = '-@0@'.format(rev_txt)
else
  profile = ''
  name_suffix = ''
  rev = ''
endif

# Identities (#73): the public fork id by default, or the private drop-in
# org.gnome.Calendar, which keeps the upstream name and metainfo.
base_application_id = get_option('app_id')
upstream_identity = base_application_id == 'org.gnome.Calendar'
if profile == ''
  application_id = base_application_id
else
  application_id = '@0@.@1@'.format(base_application_id, profile)
endif
if upstream_identity
  application_name = 'Calendar'
else
  application_name = get_option('app_name')
endif
# Public home of the fork identity: metainfo links and the weather contact.
fork_repository_url = 'https://github.com/mtharpe/gnome-calendar-fork'
if upstream_identity
  weather_contact_info = 'https://gitlab.gnome.org/GNOME/gnome-calendar/-/raw/master/gnome-calendar.doap'
  package_bugreport = 'http://bugzilla.gnome.org/enter_bug.cgi?product=' + meson.project_name()
  package_url = 'https://apps.gnome.org/Calendar/'
else
  weather_contact_info = fork_repository_url
  package_bugreport = fork_repository_url + '/issues'
  package_url = fork_repository_url
endif
# GApplication's object path for the id; the Shell search provider lives below it.
application_object_path = '/' + application_id.replace('.', '/').replace('-', '_')
search_provider_object_path = application_object_path + '/SearchProvider'
calendar_buildtype = get_option('buildtype')
development_release = calendar_minor_version.startswith('alpha') or \
                      calendar_minor_version.startswith('beta') or \
                      calendar_minor_version.startswith('rc')
calendar_debug = get_option('profile') == 'development' or calendar_buildtype.contains('debug')
enable_tracing = get_option('tracing')

cc = meson.get_compiler('c')

config_h = configuration_data()

# release tag for the about dialog and metainfo release infos
if development_release
  release_tag = calendar_version.replace('.', '~')
else
  release_tag = calendar_version
endif

# package
set_defines = [
  ['PACKAGE', meson.project_name()],
  ['PACKAGE_BUGREPORT', package_bugreport],
  ['PACKAGE_NAME', meson.project_name()],
  ['PACKAGE_STRING', '@0@ @1@'.format(meson.project_name(), calendar_version)],
  ['PACKAGE_TARNAME', meson.project_name()],
  ['PACKAGE_URL', package_url],
  ['MAJOR_VERSION', calendar_major_version],
  ['RELEASE_TAG', release_tag],
  ['PACKAGE_VERSION', calendar_version + rev],
  ['VERSION', calendar_version + rev],
  ['GETTEXT_PACKAGE', meson.project_name()],
  ['PROFILE', profile],
  ['NAME_SUFFIX', name_suffix],
  ['APPLICATION_ID', application_id],
  ['APPLICATION_NAME', application_name],
  ['SEARCH_PROVIDER_OBJECT_PATH', search_provider_object_path],
  ['WEATHER_CONTACT_INFO', weather_contact_info]
]

foreach define: set_defines
  config_h.set_quoted(define[0], define[1])
endforeach
# "Calendar" has translations; any other name is shown as given.
config_h.set10('APPLICATION_NAME_IS_CALENDAR', application_name == 'Calendar')

assert(cc.has_function('strerror'), '"strerror" not found')

# options
config_h.set('ENABLE_TRACING', enable_tracing)
config_h.set('HANDY_USE_UNSTABLE_API', true)
config_h.set_quoted('CONFERENCE_AUTH_MODE', get_option('conference_auth_mode'))

# _NL_TIME_FIRST_WEEKDAY is an enum and not a define
nl_time_first_weekday_src = '''
  #include <langinfo.h>
  int main() {
    nl_langinfo(_NL_TIME_FIRST_WEEKDAY);
  };
'''

config_h.set('HAVE__NL_TIME_FIRST_WEEKDAY', cc.compiles(nl_time_first_weekday_src),
         description: 'Define if _NL_TIME_FIRST_WEEKDAY is available')

# Not all systems support nl_langinfo (ALTMON_*)
altmon_src = '''
  /* _GNU_SOURCE is required by glibc 2.27.  */
  #define _GNU_SOURCE
  #include <langinfo.h>
  int main() {
    nl_langinfo (ALTMON_1);
    nl_langinfo (ALTMON_2);
    nl_langinfo (ALTMON_3);
    nl_langinfo (ALTMON_4);
    nl_langinfo (ALTMON_5);
    nl_langinfo (ALTMON_6);
    nl_langinfo (ALTMON_7);
    nl_langinfo (ALTMON_8);
    nl_langinfo (ALTMON_9);
    nl_langinfo (ALTMON_10);
    nl_langinfo (ALTMON_11);
    nl_langinfo (ALTMON_12);
  };
'''

config_h.set('HAVE_ALTMON', cc.compiles(altmon_src),
         description: 'Define if ALTMON_* constants are available')

# Compiler flags
common_flags = [
  '-DHAVE_CONFIG_H',
  '-DPACKAGE_LOCALE_DIR="@0@"'.format(calendar_localedir),
  '-DPACKAGE_DATA_DIR="@0@"'.format(calendar_pkgdatadir),
  '-DUI_DATA_DIR="@0@"'.format(calendar_datadir, 'style'),
  '-DEDS_DISABLE_DEPRECATED',
  '-DGWEATHER_I_KNOW_THIS_IS_UNSTABLE'
]

if calendar_debug
  common_flags += [
    '-DG_DISABLE_CAST_CHECKS',
    '-Werror=implicit-fallthrough',
  ]
elif calendar_buildtype == 'release'
  common_flags += [
    '-DG_DISABLE_ASSERT',
    '-DG_DISABLE_CHECKS',
    '-DG_DISABLE_CAST_CHECKS'
  ]
endif

add_project_arguments(common_flags, language: 'c')


################
# Dependencies #
################
foreach provider : ['zoom', 'meet', 'teams']
  config_h.set_quoted('CONFERENCE_' + provider.to_upper() + '_CLIENT_ID', get_option('conference_' + provider + '_client_id'))
  config_h.set_quoted('CONFERENCE_' + provider.to_upper() + '_REDIRECT_URI', get_option('conference_' + provider + '_redirect_uri'))
endforeach
config_h.set10('CONFERENCE_TEAMS_LIVE_VERIFIED', get_option('conference_teams_live_verified'))
config_h.set10('CONFERENCE_MEET_LIVE_VERIFIED', get_option('conference_meet_live_verified'))
config_h.set10('CONFERENCE_ZOOM_LIVE_VERIFIED', get_option('conference_zoom_live_verified'))
config_h.set10('CONFERENCE_ZOOM_LOCAL_VERIFIED', get_option('conference_zoom_local_verified'))
config_h.set10('CONFERENCE_MEET_CALENDAR_VERIFIED', get_option('conference_meet_calendar_verified'))
config_h.set10('CONFERENCE_TEAMS_CALENDAR_VERIFIED', get_option('conference_teams_calendar_verified'))
config_h.set_quoted('CONFERENCE_TEAMS_TENANT', get_option('conference_teams_tenant'))

libical_dep = dependency('libical', version: '>= 1.0')
config_h.set('HAVE_LIBICAL', libical_dep.found())
config_h.set('HAVE_ICAL_CONFERENCE', cc.has_function('icalproperty_new_conference',
  prefix: '#include <libical/ical.h>', dependencies: libical_dep))

assert(cc.has_function('icaltime_days_in_year', dependencies: libical_dep),
       'Error: icaltime_days_in_year() not found in libical!. Upgrade your libical library.')

gsettings_desktop_schemas_dep = dependency('gsettings-desktop-schemas', version: '>= 50.alpha')
libedataserverui_dep = dependency('libedataserverui4-1.0', version: '>= 3.45.1')
libedataserver_dep = dependency('libedataserver-1.2', version: '>= 3.45.1')
libecal_dep = dependency('libecal-2.0', version: '>= 3.46')
libsoup_dep = dependency('libsoup-3.0')
json_glib_dep = dependency('json-glib-1.0')
webkit_dep = dependency('webkitgtk-6.0', version: '>= 2.42')
sqlite_dep = dependency('sqlite3', version: '>= 3.31.0')
libsecret_dep = dependency('libsecret-1')
libadwaita_dep = dependency('libadwaita-1', version: '>= 1.8.alpha')
fribidi_dep = dependency('fribidi')
glib_dep = dependency('glib-2.0', version: '>= 2.90.0')
gtk_dep = dependency('gtk4', version: '>= 4.21.2')
gio_dep = dependency('gio-2.0', version: '>= 2.58.0')
gweather_dep = dependency('gweather4')
geoclue_dep = dependency('libgeoclue-2.0', version: '>=2.4')
m_dep = cc.find_library('m')

gnome = import('gnome')
i18n = import('i18n')
pkg = import('pkgconfig')

top_inc = include_directories('.')

data_dir = meson.global_source_root() / 'data'
po_dir = meson.global_source_root() / 'po'
src_dir = meson.global_source_root() / 'src'


###########
# Subdirs #
###########

subdir('data')
subdir('src')
subdir('po')
subdir('tests')
subdir('tools')

configure_file(
         output: 'config.h',
  configuration: config_h
)

summary({
  'Source': meson.global_source_root(),
  'Prefix': calendar_prefix,
})
summary({
  'Debug': calendar_debug,
  'Tracing': enable_tracing,
}, section: 'Development')


###########
# Scripts #
###########

gnome.post_install(
  glib_compile_schemas: true,
  gtk_update_icon_cache: true,
)
