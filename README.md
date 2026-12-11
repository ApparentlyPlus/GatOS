# GatOS: A Versatile, Modular Kernel for Toy-OS Builds

[![GatOS Linux](https://github.com/ApparentlyPlus/GatOS/actions/workflows/linux.yml/badge.svg)](https://github.com/ApparentlyPlus/GatOS/actions/workflows/linux.yml)
[![GatOS Windows](https://github.com/ApparentlyPlus/GatOS/actions/workflows/windows.yml/badge.svg)](https://github.com/ApparentlyPlus/GatOS/actions/workflows/windows.yml)
[![GatOS macOS](https://github.com/ApparentlyPlus/GatOS/actions/workflows/macOS.yml/badge.svg)](https://github.com/ApparentlyPlus/GatOS/actions/workflows/macOS.yml)
[![License: Custom](https://img.shields.io/badge/License-Custom-red.svg)](#license)

GatOS is a cleanly designed, modular kernel serving as the foundational layer for building toy operating systems. It is also part of my undergraduate thesis at the [University of Macedonia](https://www.uom.gr/en/dai), and serves as the backbone of a configurable, toy-OS building toolchain called PawStack.

> [!NOTE]
> This project is currently under heavy experimental development and is by no means ready for production use or general local deployment.

The first section of this README focuses on providing some insight as to the vision of this project. If you're just interested in running GatOS in your system, skip to the [Getting Started](#getting-started) section.


## Table of Contents

- [Project Overview & Background](#project-overview--background)
- [Getting Started](#getting-started)
- [Building the Toolchain from Source](#building-the-toolchain-from-source)
- [Testing](#testing)
- [Development](#development)
- [Documentation](#documentation)
- [Contributing](#contributing)
- [Transparent AI Use](#transparent-ai-use)
- [License](#license)
- [Acknowledgments](#acknowledgments)
- [Third-Party Code and Licenses](#third-party-code-and-licenses)


## Project Overview & Background

### What is PawStack?

"PawStack" is just the name I decided to use for a development toolchain that aims to drastically simplify OS development. It allows you to write code just like you would for a regular program — but instead of compiling to an application, your code is compiled directly into a complete, bootable operating system image.

This means your program ***is*** the operating system.

PawStack handles the complex parts of turning your code into low-level machine instructions that run on real hardware or emulators. The goal is to let you focus on building your OS's features without worrying about the usual technical challenges involved in OS development.

The whole toolchain is comprised of 3 components:

| Component | Description | Status |
|-----------|-------------|--------|
| **GatOS** | The current project. It is a modular kernel forming the core of PawStack. It aims to expose APIs and syscalls for core OS functionality. | **Nearly Complete** |
| **Gata** | A custom high-level programming language for writing operating systems. It will *feel* like a modern language but will be built with features that make low-level development simpler and more approachable. | **In Development** |
| **Appa** | The compiler for Gata. It takes in Gata source code and transpiles it into C code that calls GatOS's APIs. Appa constructs the kernel depending on the code's logic by leveraging the modularity of GatOS's design. The end result is a custom-configured version of GatOS for that specific Gata project. | **In Development** |

Technically, GatOS is not the end of the toolchain. Even after you have a version of GatOS generated for your Gata logic, the kernel itself still needs to be compiled into bare-metal machine code. This final build stage is handled by a GCC-based compilation toolchain, with packaging done through tools like grub-mkrescue and xorriso to produce a bootable image.

### Build Pipeline

```mermaid
graph LR
    A[Gata Source Code] --> B[Appa Compiler]
    B --> C[Custom GatOS Configuration]
    C --> D[GCC Toolchain]
    D --> E[Bootable OS Image]
```

> [!TIP]
> Currently, GatOS is the only project under development - with Gata and Appa to follow in a different Github repository once GatOS core is done.

> [!WARNING]
> It should also be noted that GatOS does not include its own bootloader, relying instead on GRUB for loading.

### What's with these names?

Glad you asked! Here's the story behind them:

**GatOS** is a playful pun on the Greek word *gatos* (meaning "male cat"), with the "OS" tacked on for "Operating System". It was inspired by a similar, more educationally focused project called [Skyl-OS](https://github.com/Billyzeim/Skyl-OS) — another pun, this time on *skylos* (meaning "male dog") — created by a close friend of mine. 

> [!TIP]
> If you're interested in learning OS development, I highly recommend checking out his work! His kernel is designed with teaching in mind (beginner to advanced concepts), while mine focuses more on optimizations, clean code, and modularity.

Following the same "cat" theme, I named the high-level language of the toolchain "**Gata**" — Greek for "female cat." It felt like the perfect fit for the language developers will use to interact with the toolchain, write code, and build their projects.

Finally, the compiler in the toolchain is called **Appa**. The name is inspired from the flying bison in Nickelodeon's animated series *"Avatar: The Last Airbender"*, a loyal companion to the main cast. The "bison" part is intentional — it's a direct nod to [GNU Bison](https://github.com/akimd/bison), the well-known syntax analysis tool used in building compilers.

"**PawStack**" is just a blend of comp-sci lingo and the animal based naming convention — perfect name for describing the entire toolchain ;)

### What is your university thesis on?

In short, my thesis focuses on developing a functional demo of the PawStack toolchain and thoroughly documenting its inner workings.

When I began, I had zero prior experience in OS development. Because of that, I see this as a great opportunity not only to deliver the demo, but also to create concise write-ups detailing my journey — what steps I took, the mistakes I made, what I omitted, what could be improved, and the features I implemented.

The end goal is for this to serve as a helpful reference in a field where accessible, beginner-friendly resources are scarce.

### Are you crazy?

Yes, absolutely. Name **one** other person who's trying to finish a 4-year degree in 3 years *while* building an entire operating system toolchain as their thesis.

This is either a feat of legendary ambition or an elaborate self-inflicted stress experiment. Possibly both.

## Getting Started

Building and running GatOS is designed to be exceedingly simple. If you have **Python 3.13+**, you can go from zero to running the kernel in two steps:

```bash
# 1. Install and configure the portable toolchain
python3 setup.py

# 2. Build and run the kernel in QEMU
python3 run.py
```

That's it!

> [!IMPORTANT]
> While the *build process* is seamless, the kernel itself is a work in progress. Features may be incomplete or unstable, and are subject to change.

### How is this possible?

Starting with `GatOS v1.7.5`, the entire build toolchain (GCC, Binutils, QEMU, GRUB, mtools, xorriso) is statically cross-compiled and bundled.

This means no dependency hell, and full portability:

* You **do not need** to install `qemu`, `gcc`, or `make` on your host machine.
* The build runs identically on **Linux** (including WSL), **Windows**, and **macOS** (Intel & Apple Silicon).

### Advanced Usage

While `python3 run.py` is enough for most cases, the script accepts several arguments for development:

| Command | Description |
| --- | --- |
| `clean` | Removes all build artifacts. |
| `build` | Compiles the kernel without launching QEMU. |
| `fast` | Builds/Runs an optimized image (O2). |
| `vfast` | Builds/Runs a highly optimized image (O3/Ofast). |
| `help` | Displays full list of available options. |

Examples:

```bash
# Clean build artifacts
python run.py clean

# Build without running in QEMU
python run.py build

# Build (or build & run) an optimized (fast) image
python run.py [build] fast

# Build (or build & run) a highly optimized (very fast) image
python run.py [build] vfast

# Display all available commands and options
python run.py help
```


## Building the Toolchain from Source

> [!CAUTION]
> **This is strongly discouraged**, even for experienced developers.
> Attempt this only if you fully understand the scale of the undertaking.

While you *can try* to build the entire toolchain statically for your own platform if you do not wish to rely on the prebuilt binaries, please understand the following realities:

* The process is **extremely complex**, fragile, and heavily dependent on the host environment.
* It required **over 3 weeks** of nonstop trial and error to complete the provided build.
* Multiple components required **custom patching**, chaining patches on top of patches just to get them to compile.
* Keeping these builds working across platforms and versions would essentially require maintaining **an entirely separate project in its own right**.
* **No support will be provided** for source builds, because quite frankly it is outside the scope of the project.

Because I understand how difficult this process is, a small collection of experimental, incomplete, and largely unmaintained build scripts is included under `docs/toolchain/`. 

They:

* are **not guaranteed to work**,
* are **not tested**,
* can **break without warning**, and
* will almost certainly require **manual intervention** and fresh patching for newer upstream releases.

These scripts exist solely for transparency and educational insight, not as a supported or reliable build pipeline. For almost all users, including developers, using the prebuilt portable toolchain is the strongly recommended and intended workflow.

## Testing

As of GatOS version `1.7.5-alpha`, a test suite has been included in the kernel itself. It is built to be run in a live environment, which means, the kernel itself will run the tests if you instruct it to do so.

### Running Tests

To build a GatOS Test image, all you need to do is specify it in `run.py`:

```bash
python run.py build test
```

To run it (aka, to run the tests):

```bash
python run.py test
```

### Current Testing Approach

Currently, most of the tests are ran locally before deployment. It is not pretty, but it works while the core functionality is being developed. There are workflows that check the debug log output for the built-in tests as well.

If you want to automate the test process in a server (just like my Github runners), you can run a headless version of QEMU with a timeout, like so:

```python
python run.py test headless timeout=15s
```

The timeout is for the runner to stop QEMU after the specified time has elapsed. After that, you are free to write your own logic to parse `debug.log` and see if any tests have failed.

## Development

### Development Workflow

The development process follows a pretty standard Git workflow:

1. **Feature Branches**: New features are developed in separate branches
2. **Manual Testing**: Test your changes using the debug output approach
3. **CI Validation**: GitHub Actions runs automated checks on the QEMU serial output
4. **Merge**: Successfully tested branches get merged back to main

### Debugging

The main debugging tool is the `QEMU_LOG()` function. It's your best friend for figuring out what's happening (or not happening) in the kernel:

```c
QEMU_LOG("Kernel booting...", TOTAL_DBG);
// ... some code ...
QEMU_LOG("Memory manager initialized", TOTAL_DBG);
// ... more code ...
QEMU_LOG("Ready to handle interrupts", TOTAL_DBG);
```

You can also use all functions defined in `debug.h`, such as `QEMU_DUMP_PMT` for example, which dumps your page table structure in QEMU.

## Documentation

A lot of documentation and writeups are available in the [`docs/`](./docs/) folder, though this is not the focus of the project. This includes development notes, architecture decisions, learning resources, and basically everything I've figured out (or struggled with) during this journey.

Please note that the documentation is NOT always up to date. This is because new features (which are merged from new branches) are subject to change. It wouldn't be smart to update the documentation with every new release, if the next one will tweak things again.

For this reason, documentation gets updated after every 2-3 merges, when features have been solidifed into the kernel.

Again, a reminder that [Skyl-OS](https://github.com/Billyzeim/Skyl-OS) is a much better resource for beginners!

## Contributing

Contributions are not open since this is my thesis and thus must be my work alone. I need to be able to demonstrate that I understand every piece of code in this project, which means I have to write it myself.

However, you can still:
- **Report Issues**: If you find bugs or have questions, feel free to open issues
- **Provide Feedback**: Suggestions and feedback are always welcome through issues
- **Follow Along**: Watch the repository if you're interested in seeing how this progresses

Once the thesis is complete, I might consider opening it up for contributions, but that's a decision for future me.


## Transparent AI Use

[Contributing](#contributing) says every line here has to be mine, but (as of writing this) it's almost 2027. Agents are part of the everyday workflow of thousands of engineers around the globe, some leaning on them a little, some a lot. Pawstack is a large, ambitious project, and I would be doing the community and my supervisors a disservice if I didn't disclose how these tools were used in it.

Here, AI agents are (were?) used almost exclusively for testing and for components that aren't critical to the project. You don't have to take my word for it either, because those files say so themselves: their header credits the model, next to my handle wherever we wrote it together. In this repository, that's:

- ulibc's `stdlib.c` and `stdlib.h` (Claude Opus 5.5)
- The dashboard, `src/kernel/drivers/dashboard.c` (with GPT 6 Luna)

Where they really shine, though, is bug fixing. Sometimes an agent stumbles on a bug while cross checking my code, sometimes I find one and hand it over, and sometimes it uncovers ways my code could break that I would never in a million years have thought of myself. Whichever it is, a fix only ever repairs existing functionality and never adds anything new. Every single one goes through me before it makes it into the repos. Some get tweaked, some get turned down, and the rest go in without attribution. They're usually small, and by the time they land, I've checked them and they're as much mine as the code around them.

Everything else, from the design and the architecture to the features themselves, is mine. For better or worse. Probably for worse.

## License

This project is licensed under a strict custom license that does not allow for replication of the code without explicit consent. I am unsure how this project will be used in the future, so the licensing is restrictive for now.

See the [LICENSE](LICENSE) file for details. It covers the code I wrote. Third-party code keeps its own license, see [Third-Party Code and Licenses](#third-party-code-and-licenses).

The restrictive nature is partly due to academic requirements and partly because I haven't decided what I want to do with this project long-term. This may change after thesis completion.

## Acknowledgments

- [Skyl-OS](https://github.com/Billyzeim/Skyl-OS) - A fantastic educational OS project from my dear friend, u/Billyzeim
- [The OS-Dev Wiki](https://wiki.osdev.org/Expanded_Main_Page) - The best starting place for OS development, with plenty of information on how to start.
- [MittOS64](https://github.com/thomasloven/mittos64) - Very good documentation that helped me through a lot of the struggles so far
- [Simple-OS](https://github.com/httpe/simple-os) - An already self-hosted modern kernel with libc ported, plenty useful for peeking inside implementations
- [OS-Series](https://github.com/davidcallanan/os-series/) - Helped me boostrap the entire project
- [OSDev-Notes](https://github.com/dreamportdev/Osdev-Notes/tree/master) - A book like no other, perfect for understanding every single detail of OS development

## Third-Party Code and Licenses

The [license](#license) above covers the code I wrote. Everything below keeps its own license, and the notices that come with it are preserved in the source files.

### In this repository

| Component | Where | Upstream | License |
|---|---|---|---|
| printf, sprintf, snprintf | `src/klibc/stdio.*`, `src/ulibc/stdio.*` | [mpaland/printf](https://github.com/mpaland/printf) by Marco Paland | MIT |
| Windows `grub-mkrescue` port and GRUB patch notes | `docs/toolchain/` | [GNU GRUB](https://www.gnu.org/software/grub/) | GPL-3.0-or-later |


### Prebuilt toolchain

The toolchain that `appa install` and `setup.py` download is assembled from several upstream projects. Each keeps its own license. The upstream sources are linked below, and the scripts, patches and notes I used to build or modify them are in [`docs/toolchain/`](./docs/toolchain/).

| Component | Where it comes from | License |
|---|---|---|
| GCC and GNU Binutils (`x86_64-elf`) | [lordmilko/i686-elf-tools](https://github.com/lordmilko/i686-elf-tools) on Linux and Windows. Built with [osxcross](https://github.com/tpoechtrager/osxcross) on macOS | GPL-3.0-or-later (GCC also has the Runtime Library Exception) |
| [GRUB](https://www.gnu.org/software/grub/) 2.14 | [ftp.gnu.org/gnu/grub](https://ftp.gnu.org/gnu/grub/), with the patches in `docs/toolchain/` | GPL-3.0-or-later |
| [QEMU](https://www.qemu.org/) | [lucasmz1/Qemu-AppImage](https://github.com/lucasmz1/Qemu-AppImage) on Linux, [qemu.org](https://www.qemu.org/download/#windows) builds on Windows, built from source on macOS | GPL-2.0, with some parts under other licenses |
| [xorriso](https://www.gnu.org/software/xorriso/) 1.5.2 | [ftp.gnu.org/gnu/xorriso](https://ftp.gnu.org/gnu/xorriso/) on Linux and macOS, [PeyTy/xorriso-exe-for-windows](https://github.com/PeyTy/xorriso-exe-for-windows) on Windows | GPL-3.0-or-later |
| [mtools](https://github.com/hamishcoleman/mtools) | Built from source | GPL-3.0-or-later |

## Note to Readers

There’s a lot I want to build and many features I hope to implement in a very short time. Because of this, the README will likely evolve as the project progresses — with better documentation and clearer explanations of the project’s structure.  

For now, completing the project takes priority, so some parts remain unfinished or unexplained. Rest assured, these will be clarified once the initial rush is over. Thanks for your patience and interest!
