# COMP2017/9017 Assignment 2

Build:

```sh
make
```

Run:

```sh
./animate_server <threadpool size>
./animate_client <server pid>
```

The server looks for `users.txt` in the same directory as the executable. If an
official `libanimate.a` is placed in this directory, the Makefile links the
server against it. Otherwise, `animate_compat.c` is compiled as a small local
compatibility implementation so the client/server protocol can be tested.

Clean build and runtime files:

```sh
make clean
```
