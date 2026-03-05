# AGENTS.md - Verilator Developer Guide

This file provides essential information for AI agents working on the Verilator codebase.

## Overview

Verilator is a SystemVerilog simulator and linting tool. It translates synthesizable
SystemVerilog into C++ or SystemC. The codebase is primarily C++ with Python test
scripts and some Perl.

## Build Commands

### Building Verilator

```bash
# Configure first (if not already configured)
./configure

# Build the entire project
make -j$(nproc)

# Build with warnings as errors (recommended for development)
./configure --enable-ccwarn
make -j$(nproc)

# Build with coverage support
./configure --enable-longtests --enable-dev-gcov
make -j$(nproc)
```

### Running Tests

```bash
# Run all tests (smoke tests + examples)
make test

# Run full regression tests (requires --enable-longtests during configure)
./configure --enable-longtests
make test

# Run a single test manually
test_regress/t/t_EXAMPLE.py

# Run specific test scenarios
cd test_regress
make vlt        # Run Verilator single-threaded tests
make vltmt      # Run Verilator multi-threaded tests
make test-snap  # Take snapshot for comparison
make test-diff  # Compare changes
```

### Code Formatting

```bash
# Format all code (C, CMake, Python, YAML)
make format

# Format only C/C++ code (requires clang-format-18)
make format-c

# Format Python code
make format-py

# Format CMake files
make format-cmake
```

### Coverage

```bash
# Build with coverage and run tests
make test
make coverage-view

# Clear coverage data
make coverage-zero
```

## Code Style Guidelines

### General Principles

- **Language**: C++14 (maintained for C17/C20 compatibility)
- **Python**: Follows PEP8 via yapf
- **Verilog**: 2-space indentation, `begin` on same line as keyword

### C/C++ Naming Conventions

- Use **mixedCapsSymbols** (not under_scored_symbols)
- Use **"p" suffix** on pointer variables (e.g., `nodep`, `astp`)
- Comment every member variable
- Use `///` for public API documentation in the `include/` directory

### C/C++ Formatting

- 4 spaces per indentation level, no tabs
- 2 spaces between code and comment start
- 1 space after `if`/`for`/`switch`/`while` keywords
- No spaces before semicolons
- No spaces between function name and open parenthesis
- Use `clang-format-18` for automatic formatting

### Include Order (managed by clang-format)

1. Precompiled headers (`V3Pch*.h`)
2. Special config headers (`verilated_config.h`, `verilatedos.h`)
3. Runtime headers (`verilated*.h`)
4. Internal headers (`V3*.h`)
5. Generated headers (`V3*__gen*.h`)
6. Other non-system headers (`".*"`)
7. Simple system headers (`<[[:alnum:]_.]+>`)
8. Other system headers (`<.*>`)

### AST Conventions

- Use `nodep` as the variable name for AST node pointers
- Follow the `AstNode*` prefix pattern for abstract base classes
- Non-abstract subclasses should be concrete (not prefixed with `AstNode`)

### Python Style

- Follow PEP8 (column limit 99)
- Formatted automatically with yapf (see `.style.yapf`)

## Test Structure

### Test Files

- Located in `test_regress/t/`
- Python test drivers (`.py` files)
- Test files use the naming pattern `t_<category>_<name>.py`
- Bad tests should have `_bad` suffix

### Writing Tests

```python
# Basic test structure
import os
import sys

cflags = '-Wall'
ldflags = ''

def compile(test):
    test.compile(gccflags=cflags, ldflags=ldflags)

def sim(test):
    test.simulate()

def test():
    # Test implementation
    pass
```

## Error Handling

- Use `UINFO(level)` for debug messages (controlled by `--debug` and `--debugi`)
- Use `v3fatal`, `v3error`, `v3warn` for error reporting
- Return appropriate exit codes (0 for success, non-zero for failure)

## Common Debug Options

```bash
# Enable debug output
verilator --debug ...

# Control debug level (default 3)
verilator --debug --debugi 5 ...

# Debug specific file
verilator --debug --debugi-V3Width 9 ...

# Generate .tree files (AST dumps)
verilator --debug --dump-tree ...

# Generate .dot files (graphviz)
verilator --debug --dump-dot ...
```

## Git Commit Message Format

Use one of these prefixes:
- `Add <feature> (#1234)` - New features
- `Fix <item> (#1234)` - Bug fixes
- `Improve <item> (#1234)` - Improvements
- `Optimize <item> (#1234)` - Performance
- `Support <feature> (#1234)` - IEEE feature support
- `Internals: <change> (#1234)` - Developer-only changes
- `CI: <change> (#1234)` - GitHub Actions changes
- `Tests: <change> (#1234)` - Test changes

Add "No functional change." or "No functional change expected." for non-user-visible changes.

## Additional Resources

- [Verilator Internals Documentation](docs/internals.rst)
- [Contributing Guide](docs/CONTRIBUTING.rst)
- [Installation Guide](docs/guide/install.rst)
