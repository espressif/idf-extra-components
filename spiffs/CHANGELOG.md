# Changelog

All notable changes to this component will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.0.0] - 2026-12-09

### Added

- Initial standalone release of the SPIFFS component, moved from ESP-IDF `components/spiffs`.
- ESP-IDF VFS integration (`esp_vfs_spiffs_register()`), `spiffs_create_partition_image()` CMake helper, and `spiffsgen.py`.
