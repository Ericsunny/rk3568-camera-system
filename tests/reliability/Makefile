# Read-only health diagnostics. No V4L2, system services or hardware needed.
OUT := build/host-next
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Werror
FLAGS := $(CXXFLAGS) -pthread
HEADERS := src/health/product.h src/health/result_age.h src/health/status.h src/health/readiness.h \
           src/health/channel.h src/detect/result_match.h src/storage/volume.h src/resource/unique.h

.PHONY: test check-health
test: check-health check-recovery check-release

.PHONY: check-release
check-release:
	mkdir -p $(OUT)
	$(CXX) $(FLAGS) tests/reliability/test_release.cpp -Wl,--wrap=fstatvfs -o $(OUT)/test_release
	$(OUT)/test_release

.PHONY: check-recovery
check-recovery: $(OUT)/camera_health
	$(MAKE) $(OUT)/test_service $(OUT)/test_supervisor
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service observe
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service observe-lease
	timeout 45 $(OUT)/test_supervisor $(OUT)/test_service guarded
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service guarded-orphan
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service guarded-damage
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service guarded-lease
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service guarded-enrollment
	timeout 15 $(OUT)/test_supervisor $(OUT)/test_service guarded-retiring
	@set -e; for mode in observe-lock observe-conflict guarded-lock guarded-temp guarded-retiretmp guarded-historical \
		guarded-budget guarded-budgetbad guarded-epoch; do \
		timeout 15 $(OUT)/test_supervisor $(OUT)/test_service $$mode; \
	done

check-health: $(OUT)/camera_health $(OUT)/test_health
	timeout 15 $(OUT)/test_health $(OUT)/camera_health

$(OUT)/camera_health: tools/camera_health.cpp $(HEADERS)
	mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@

$(OUT)/test_health: tests/reliability/test_health.cpp $(HEADERS)
	mkdir -p $(OUT)
	$(CXX) $(FLAGS) $< -o $@
