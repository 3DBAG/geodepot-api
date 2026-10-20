default:
    @just --list

build:
    cmake --preset dev
    cmake --build --preset dev

test: build
    ctest --preset dev

test-unit:
    cmake -S . -B build/unit -DCMAKE_BUILD_TYPE=Release -DGD_BUILD_TESTING=ON -DGD_BUILD_APPS=ON -DGD_BUILD_INTEGRATION=OFF
    cmake --build build/unit --target geodepot-unit-tests
    ctest --test-dir build/unit --output-on-failure -R geodepot-unit-tests

test-integration:
    cmake -S . -B build/integration -DGD_BUILD_TESTING=ON -DGD_BUILD_APPS=ON
    cmake --build build/integration --target test-integration

release:
    cmake --preset release
    cmake --build --preset release
