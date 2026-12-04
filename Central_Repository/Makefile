# Makefile for Central Repository

CC = gcc
CFLAGS = -Wall -Wextra -g -pthread
LDLIBS = -lsqlite3  # Linker libraries
TARGET = cr
SRC = CR.c

# Default target
all: $(TARGET)

# Compiling and linking, including necessary libraries
$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(SRC) -o $(TARGET) $(LDLIBS)

# Cleaning up build artifacts (the repository database and stored files are kept)
clean:
	rm -f $(TARGET)

.PHONY: all clean
