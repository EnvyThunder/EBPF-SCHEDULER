FROM ubuntu:24.04

# Prevent interactive prompts during package installation
ENV DEBIAN_FRONTEND=noninteractive

# Update and install necessary build tools and eBPF dependencies
RUN apt-get update && apt-get install -y \
    build-essential \
    clang \
    llvm \
    lld \
    libelf-dev \
    libbpf-dev \
    linux-tools-common \
    linux-tools-generic \
    linux-headers-generic \
    python3 \
    python3-pip \
    python3-dev \
    python3-venv \
    sudo \
    git \
    pkg-config \
    vim \
    && rm -rf /var/lib/apt/lists/*

# Set up a virtual environment for Python dependencies
RUN python3 -m venv /opt/venv
ENV PATH="/opt/venv/bin:$PATH"

# Install Python packages for the userspace daemon
RUN pip install torch numpy psutil

# Set the working directory
WORKDIR /app

# The default command will just keep the container alive or run a bash shell
CMD ["/bin/bash"]
