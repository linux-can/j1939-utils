# j1939-utils

J1939 and ISOBUS (ISO 11783) applications for the Linux CAN subsystem
(aka SocketCAN). They use the `CAN_J1939` sockets of the Linux kernel.

This code was split off from [can-utils](https://github.com/linux-can/can-utils),
which still contains the simple J1939 tools like j1939acd, j1939cat, j1939spy
and j1939sr.

#### ISOBUS file server (ISO 11783-13)
* isobusfs-cli : ISOBUS file client
* isobusfs-srv : ISOBUS file server

#### J1939 time and date
* j1939-timedate-cli : time and date client
* j1939-timedate-srv : time and date server

#### J1939 vehicle position
* j1939-vehicle-position-srv : vehicle position server (needs libgps)

### Build

With make (j1939-vehicle-position-srv is built if libgps is found):

    make
    make install

With cmake:

    cmake -B build -DENABLE_GPS=ON
    cmake --build build
