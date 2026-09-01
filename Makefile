# Makefile for the Neural CPU Scheduler

# Docker settings
IMAGE_NAME = ebpf-scheduler-build
CONTAINER_NAME = ebpf-scheduler-dev

.PHONY: all docker-build docker-run docker-shell clean

all: docker-build

# Build the Docker image
docker-build:
	docker build -t $(IMAGE_NAME) .

# Run the Docker container interactively, mounting the current directory to /app
docker-run:
	docker run -it --rm \
		--name $(CONTAINER_NAME) \
		-v $(PWD):/app \
		--privileged \
		$(IMAGE_NAME)

# Open a shell in the running container (if it's already running in the background)
docker-shell:
	docker exec -it $(CONTAINER_NAME) /bin/bash

# Target to compile the eBPF code (will be run inside the container)
# We will expand this once we write the C code.
bpf:
	@echo "Compiling eBPF code... (to be implemented)"

clean:
	@echo "Cleaning up..."
