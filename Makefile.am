ACLOCAL_AMFLAGS = -I m4
# Avoid shadowing the C++ <version> header with VERSION on case-insensitive filesystems.
DEFAULT_INCLUDES =
CONFIGURE_DEPENDENCIES = $(srcdir)/VERSION
AM_CPPFLAGS = -I$(top_srcdir)/src -I$(top_srcdir)/third_party \
  -I$(top_builddir)/generated -I$(top_srcdir)/generated \
  -I$(top_builddir)/generated/pinyin -I$(top_srcdir)/generated/pinyin \
  $(XS_SCWS2_CPPFLAGS) $(XAPIAN_CXXFLAGS) $(LIBEVENT_CFLAGS) $(SQLITE_CFLAGS) $(CRYPTO_CFLAGS)
AM_CXXFLAGS = $(XS_CXXFLAGS)
AM_LDFLAGS = $(XS_LDFLAGS) $(XS_RPATH)
LDADD = libxs.la $(XAPIAN_LIBS) $(LIBEVENT_LIBS) $(SQLITE_LIBS) $(CRYPTO_LIBS)
bin_PROGRAMS = xunsearch2
xunsearch2_SOURCES = src/main.cpp
src/xunsearch2-main.$(OBJEXT): Makefile $(srcdir)/VERSION
xunsearch2_CPPFLAGS = $(AM_CPPFLAGS) -DXS_DEFAULT_CONFIG='"$(XS_DEFAULT_CONFIG)"' -DXS_DEFAULT_DATA='"$(XS_DEFAULT_DATA)"'
noinst_LTLIBRARIES = libxs.la
src/api.lo: generated/resources.hpp
src/pinyin.lo: generated/pinyin/pinyin_data.hpp generated/pinyin/table.inc
libxs_la_SOURCES = src/api.cpp \
  src/authorization.cpp \
  src/candidates.cpp \
  src/coordinator.cpp \
  src/dictionary.cpp \
  src/diagnostics.cpp \
  src/document_index.cpp \
  src/engine.cpp \
  src/facets.cpp \
  src/fields.cpp \
  src/http.cpp \
  src/import_policy.cpp \
  src/index_storage.cpp \
  src/ipc.cpp \
  src/log_calendar.cpp \
  src/pinyin.cpp \
  src/process_title.cpp \
  src/runtime.cpp \
  src/scws_context.cpp \
  src/search_log.cpp \
  src/search_options.cpp \
  src/search_query.cpp \
  src/snippets.cpp \
  src/storage.cpp \
  src/supervisor.cpp \
  src/synonyms.cpp \
  src/authorization.hpp \
  src/candidates.hpp \
  src/core.hpp \
  src/dictionary.hpp \
  src/diagnostics.hpp \
  src/document_index.hpp \
  src/facets.hpp \
  src/fields.hpp \
  src/import_policy.hpp \
  src/index_storage.hpp \
  src/ipc.hpp \
  src/log_calendar.hpp \
  src/pinyin.hpp \
  src/process_title.hpp \
  src/runtime.hpp \
  src/scws_context.hpp \
  src/search_log.hpp \
  src/search_options.hpp \
  src/search_query.hpp \
  src/snippets.hpp \
  src/storage.hpp \
  src/synonyms.hpp \
  src/worker_pool.hpp

WEB_INPUTS = docs/http-help.html docs/openapi.json docs/api-ui.html \
  third_party/swagger-ui/swagger-ui-bundle.js third_party/swagger-ui/swagger-ui.css
PINYIN_INPUTS = third_party/pinyin/sources.json third_party/pinyin/characters.txt \
  third_party/pinyin/phrases.txt third_party/pinyin/phrases-extra.txt third_party/pinyin/overrides.txt
PREPARED = generated/resources.hpp generated/http-help.html generated/openapi.json generated/api-ui.html generated/pinyin/table.inc \
  generated/pinyin/table.json generated/pinyin/pinyin_data.hpp
EXTRA_DIST = Dockerfile .dockerignore docker/build.sh docker/entrypoint.sh tests/docker.py bootstrap release.sh VERSION COPYING RELEASE.md README.md TODO.md scripts/release.py scripts/version.py tests/release.py $(WEB_INPUTS) $(PINYIN_INPUTS) $(PREPARED) \
  scripts/generate_resources.py scripts/generate_pinyin.py \
  tools/xs-backup.py tests/controller.py tests/distribution.py tests/configure.py tests/startup.py tests/scws_context.py tests/pinyin_resources.py \
  tests/integration.py tests/lifecycle.py tests/diagnostics.py tests/stability.py tests/filesystem_fault.py tests/storage_fault_case.py tests/linux_tmpfs_fault.py tests/backup.py tests/load_smoke.py tests/data/pinyin-cases.tsv \
  tests/fixtures/README.md tests/fixtures/scws2-clone.xdb.gz tests/fixtures/scws2-clone.tsv \
  third_party/pinyin/README.md third_party/pinyin/pinyin-data.LICENSE \
  third_party/pinyin/phrase-pinyin-data.LICENSE \
  third_party/nlohmann/json.hpp third_party/nlohmann/LICENSE.MIT \
  third_party/swagger-ui/LICENSE third_party/swagger-ui/NOTICE \
  third_party/swagger-ui/swagger-ui-bundle.js.LICENSE.txt docs/validation.md docs/design-discussion.md docs/write-profile-2026-12-12.json \
  docs/capacity-2026-12-07.json docs/enospc-2026-12-07.json \
  docs/capacity-32-macos-2026-12-08.json docs/write-profile-macos-2026-12-08.json \
  docs/linux-2026-12-08.json docs/capacity-32-linux-2026-12-08.json docs/write-profile-linux-2026-12-08.json \
  docs/enospc-linux-2026-12-08.json docs/overload-128-linux-2026-12-08.json \
  docs/drain60-linux-2026-12-08.json

if MAINTAINER_MODE
BUILT_SOURCES = generated/resources.hpp generated/http-help.html generated/openapi.json generated/api-ui.html generated/pinyin/pinyin_data.hpp generated/pinyin/table.inc generated/pinyin/table.json
generated/resources.hpp: $(srcdir)/VERSION $(WEB_INPUTS) $(srcdir)/scripts/generate_resources.py
	$(AM_V_GEN)$(PYTHON) $(srcdir)/scripts/generate_resources.py --output-dir generated
generated/http-help.html generated/openapi.json generated/api-ui.html: generated/resources.hpp
	@test -f $@ || { rm -f generated/resources.hpp; $(MAKE) $(AM_MAKEFLAGS) generated/resources.hpp; }
generated/pinyin/pinyin_data.hpp: $(PINYIN_INPUTS) $(srcdir)/scripts/generate_pinyin.py $(srcdir)/src/pinyin.cpp
	$(AM_V_GEN)$(PYTHON) $(srcdir)/scripts/generate_pinyin.py --output-dir generated/pinyin
# These byproducts normally accompany the fingerprint header. Restore a missing
# byproduct before compilation, including in a parallel developer build.
generated/pinyin/table.inc generated/pinyin/table.json: generated/pinyin/pinyin_data.hpp
	@test -f $@ || { rm -f generated/pinyin/pinyin_data.hpp; $(MAKE) $(AM_MAKEFLAGS) generated/pinyin/pinyin_data.hpp; }
endif

# Release production needs Python; configure/make/install from the archive do not.
dist-hook:
	rm -f "$(distdir)/generated/resources.hpp" "$(distdir)/generated/pinyin/table.inc" "$(distdir)/generated/pinyin/table.json" "$(distdir)/generated/pinyin/pinyin_data.hpp"
	@test "x$(PYTHON)" != xno || { echo 'make dist requires Python 3.9+; ordinary release builds do not' >&2; exit 1; }
	$(PYTHON) $(srcdir)/scripts/generate_resources.py --output-dir "$(distdir)/generated"
	$(PYTHON) $(srcdir)/scripts/generate_pinyin.py --output-dir "$(distdir)/generated/pinyin"

nodist_bin_SCRIPTS = tools/xunsearch2ctl
nodist_pkgdata_DATA = etc/xunsearch2.conf
# In a release, prepared documents live in the source tree. Maintainer builds
# render the current VERSION into build-local documents instead.
if MAINTAINER_MODE
nodist_pkgdata_DATA += generated/http-help.html generated/openapi.json generated/api-ui.html
else
nodist_pkgdata_DATA += $(srcdir)/generated/http-help.html $(srcdir)/generated/openapi.json $(srcdir)/generated/api-ui.html
endif
projectlicensedir = $(pkgdatadir)/licenses/xunsearch2
dist_projectlicense_DATA = COPYING
swaggerdir = $(pkgdatadir)/swagger-ui
dist_swagger_DATA = third_party/swagger-ui/swagger-ui-bundle.js third_party/swagger-ui/swagger-ui.css \
  third_party/swagger-ui/LICENSE third_party/swagger-ui/NOTICE third_party/swagger-ui/swagger-ui-bundle.js.LICENSE.txt
pinyinlicensedir = $(pkgdatadir)/licenses/pinyin
dist_pinyinlicense_DATA = third_party/pinyin/pinyin-data.LICENSE third_party/pinyin/phrase-pinyin-data.LICENSE
jsonlicensedir = $(pkgdatadir)/licenses/nlohmann
dist_jsonlicense_DATA = third_party/nlohmann/LICENSE.MIT
# Keep administrator configuration across install/upgrade; the current example
# is also available under share/xunsearch2/xunsearch2.conf.
install-data-hook:
	$(MKDIR_P) "$(DESTDIR)$(sysconfdir)"
	@test -e "$(DESTDIR)$(sysconfdir)/xunsearch2.conf" || test -L "$(DESTDIR)$(sysconfdir)/xunsearch2.conf" || $(INSTALL_DATA) -m 600 etc/xunsearch2.conf "$(DESTDIR)$(sysconfdir)/xunsearch2.conf"
	$(MKDIR_P) "$(DESTDIR)$(bindir)"
	$(INSTALL_SCRIPT) $(srcdir)/tools/xs-backup.py "$(DESTDIR)$(bindir)/xs-backup"
uninstall-hook:
	@if test ! -L "$(DESTDIR)$(sysconfdir)/xunsearch2.conf" && test -f "$(DESTDIR)$(sysconfdir)/xunsearch2.conf" && cmp -s "$(DESTDIR)$(sysconfdir)/xunsearch2.conf" etc/xunsearch2.conf; then rm -f "$(DESTDIR)$(sysconfdir)/xunsearch2.conf"; fi
	rm -f "$(DESTDIR)$(bindir)/xs-backup"

EXTRA_PROGRAMS = pinyin_bench storage_bench
pinyin_bench_SOURCES = tests/pinyin_bench.cpp
storage_bench_SOURCES = tests/storage_bench.cpp
check_PROGRAMS = import_policy_test fields_test runtime_test pinyin_test log_calendar_test scws_context_test index_fixture
import_policy_test_SOURCES = tests/import_policy_test.cpp
fields_test_SOURCES = tests/fields_test.cpp
runtime_test_SOURCES = tests/runtime_test.cpp
pinyin_test_SOURCES = tests/pinyin_test.cpp
log_calendar_test_SOURCES = tests/log_calendar_test.cpp
scws_context_test_SOURCES = tests/scws_context_test.cpp
index_fixture_SOURCES = tests/index_fixture.cpp
# pinyin_test accepts the corpus as its argument through a small test driver.
TESTS = import_policy_test fields_test runtime_test log_calendar_test tests/check-pinyin.sh
EXTRA_DIST += tests/check-pinyin.sh
TESTS_ENVIRONMENT = PYTHONDONTWRITEBYTECODE=1 XS_TEST_PYTHON='$(PYTHON)' XS_TEST_BUILD='$(abs_builddir)' XS_TEST_SOURCE='$(abs_srcdir)' XS_TEST_PINYIN='$(abs_builddir)/generated/pinyin'
if HAVE_PYTHON
TESTS += tests/check-scws.sh tests/check-pinyin-resources.sh
EXTRA_DIST += tests/check-scws.sh tests/check-pinyin-resources.sh
endif
check-http: $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'HTTP tests require Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/integration.py $(abs_builddir)/xunsearch2
check-dist: dist
	@test "x$(PYTHON)" != xno || { echo 'Distribution validation requires Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/distribution.py $(abs_builddir)/$(PACKAGE)-$(VERSION).tar.gz --xapian-config="$(XAPIAN_CONFIG)" --controller-tests
check-startup: xunsearch2
	@test "x$(PYTHON)" != xno || { echo 'Startup tests require Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/startup.py $(abs_builddir)/xunsearch2
check-release:
	@test "x$(PYTHON)" != xno || { echo 'Release tests require Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/release.py
.PHONY: check-startup check-release
check-controller: xunsearch2 tools/xunsearch2ctl
	@test "x$(PYTHON)" != xno || { echo 'Controller tests require Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/controller.py $(abs_builddir)/tools/xunsearch2ctl $(abs_builddir)/xunsearch2
check-backup: $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'Backup tests require Python 3.9+' >&2; exit 1; }
	@test "x$(XAPIAN_CHECK)" != xno || { echo 'Backup validation requires xapian-check' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/backup.py $(abs_builddir)/xunsearch2 $(XAPIAN_CHECK)
.PHONY: check-http check-backup check-controller check-dist

check-diagnostics: $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'Diagnostic tests require Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/diagnostics.py $(abs_builddir)/xunsearch2
.PHONY: check-diagnostics

check-stability: $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'Stability validation requires Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/stability.py $(abs_builddir)/xunsearch2 --output $(abs_builddir)/stability.json
.PHONY: check-stability

check-filesystem: $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'Filesystem fault validation requires Python 3.9+' >&2; exit 1; }
	@test "x$(XAPIAN_CHECK)" != xno || { echo 'Filesystem fault validation requires xapian-check' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/filesystem_fault.py $(abs_builddir)/xunsearch2 --xapian-check="$(XAPIAN_CHECK)" --output $(abs_builddir)/filesystem-fault.json
.PHONY: check-filesystem

# Custom HTTP/fault checks must exercise the current server, even when invoked directly.
check-http check-backup check-diagnostics check-stability check-filesystem: xunsearch2

check-configure:
	@test "x$(PYTHON)" != xno || { echo 'Configure validation requires Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/configure.py $(abs_srcdir) --xapian-config="$(XAPIAN_CONFIG)"
.PHONY: check-configure

check-lifecycle: xunsearch2 $(check_PROGRAMS)
	@test "x$(PYTHON)" != xno || { echo 'Lifecycle validation requires Python 3.9+' >&2; exit 1; }
	$(PYTHON) $(srcdir)/tests/lifecycle.py $(abs_builddir)/xunsearch2
.PHONY: check-lifecycle
