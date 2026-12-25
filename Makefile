# Thin developer and agent facade for local verification and pinned container builds.
# Security-sensitive and live-device operations (scripts/sign-ota.sh, scripts/deploy-ota.py,
# scripts/ulp-migration.py, scripts/serve-installer.py, scripts/record-bench.py,
# git push, gh pr) intentionally stay on explicit unchained CLI commands so Antigravity
# safety hooks and user approvals remain transparent and fail-closed.
.DEFAULT_GOAL := help
.NOTPARALLEL:

SUITE ?=
RUNTIME_ARGS := $(foreach s,$(SUITE),--suite $(s))

.PHONY: help check check-host check-firmware check-full \
        fetch fetch-check format-check format \
        test-contracts test-hooks test-mock test-runtime test-ui test-browser test \
        test-sanitizers test-sanitizers-host \
        build build-uart build-dev build-ulp-bridge build-all hooks clean

help: ## Show available local development targets
	@echo "supramatic-hcp-esp32 — local developer facade (GNU Make 3.81+)"
	@echo ""
	@echo "Usage: make <target>   (for test-runtime / test-sanitizers*: SUITE=\"ota syslog\")"
	@echo ""
	@grep -E '^[a-zA-Z0-9_-]+:.*?## .*$$' $(MAKEFILE_LIST) | awk 'BEGIN {FS = ":.*?## "}; {printf "  %-22s %s\n", $$1, $$2}'

check: ## Run tiered local verification gates and write HEAD receipt (auto by diff)
	./scripts/check-local.sh

check-host: ## Run host-only verification gates (Tier 1 + Tier 2 host & sanitizers, no SDK builds)
	./scripts/check-local.sh --host-only

check-firmware: ## Run local verification gates including 3-profile Docker SDK builds
	./scripts/check-local.sh --firmware

check-full: ## Run complete local verification gates including UART Matter & ULP bridge
	./scripts/check-local.sh --full

fetch: ## Fetch and verify pinned vendor components (offline worktree-seeded when available)
	python3 scripts/fetch-components.py

fetch-check: ## Verify fetched vendor components offline
	python3 scripts/fetch-components.py --check

format-check: ## Check first-party C++ formatting (clang-format 18)
	./scripts/run-format-check.sh

format: ## Format first-party C++ files in place (clang-format 18)
	./scripts/run-format-check.sh --fix

test-contracts: ## Run source, partition, pin, Renovate, and agent-setup contract tests
	./scripts/run-contract-tests.sh

test-hooks: ## Run Antigravity safety-hook and PR-gate selftests
	./tools/agent-hooks/selftest.sh

test-mock: ## Run fast IDF-free host C++ logic and fuzz tests
	./scripts/run-mock-tests.sh

test-runtime: ## Run runtime integration and UI suites (optional SUITE="ota syslog")
	./scripts/run-runtime-integration-tests.sh $(RUNTIME_ARGS)

test-ui: ## Run Node.js home-network UI and web installer tests
	./scripts/run-runtime-integration-tests.sh --suite home-ui --suite installer

test-browser: ## Run offline real-browser Playwright UI tests (Docker)
	./scripts/test-home-browser.sh

test: test-contracts test-hooks test-mock test-runtime ## Run all fast host tests (no Docker)

test-sanitizers: ## Run Linux ASan/UBSan/LSan suite in pinned ESP-IDF Docker (optional SUITE=...)
	./scripts/idf-docker.sh scripts/run-sanitizer-tests.sh $(RUNTIME_ARGS)

test-sanitizers-host: ## Run ASan/UBSan suite directly on host (optional SUITE=...)
	./scripts/run-sanitizer-tests.sh $(RUNTIME_ARGS)

build: ## Build product ULP firmware (homekit_matter --transport ulp) in pinned Matter Docker
	./scripts/matter-docker.sh scripts/ci-build-all.sh --transport ulp homekit_matter

build-uart: ## Build UART homekit_matter firmware in pinned Matter Docker
	./scripts/matter-docker.sh scripts/ci-build-all.sh homekit_matter

build-dev: ## Build development profiles (bus_only, homekit) in pinned ESP-IDF Docker
	./scripts/idf-docker.sh scripts/ci-build-all.sh bus_only homekit

build-ulp-bridge: ## Build ULP and verify authenticated resident import with a disposable key
	bash scripts/ci-build-ulp-bridge.sh

build-all: ## Build bus_only, homekit, homekit_matter (ULP + UART) sequentially
	$(MAKE) build-dev
	$(MAKE) build
	$(MAKE) build-uart

hooks: ## Enable repository Git hooks (.githooks/)
	git config core.hooksPath .githooks
	@echo "Git hooks enabled: $$(git config core.hooksPath)"

clean: ## Remove local build outputs and Python caches (keeps .cache/ and dist/)
	rm -rf build
	find scripts test integrations tools -name '__pycache__' -type d -prune -exec rm -rf {} +
