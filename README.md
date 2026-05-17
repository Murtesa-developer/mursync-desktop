# Mursync Desktop Server

A GTK3 desktop server for Mursync that allows phone control of DND and screen lock.

## License

This project is licensed under the terms in `LICENSE`.

## Author

Original author: Murtesa Developer

## Build

### Dependencies

- `pkg-config`
- `gtk+-3.0`
- `openssl`
- `pthread`
- C++11-capable compiler (e.g. `g++`)
- `cmake`

### Build steps

From the project root:

```bash
mkdir -p build
cd build
cmake ..
make
```

If the build directory already exists, you can also run:

```bash
make -f build/Makefile
```

## Run

From the `build` directory:

```bash
./mursync_gui
```

## Notes

- Keep the project name, original author credit, and this README if you redistribute or modify the software.
- This project grants broad reuse rights as long as the above credits remain intact.
