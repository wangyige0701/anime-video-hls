const { spawnSync } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

const rootDir = __dirname;
const buildDir = path.join(rootDir, "build");
const mode = process.argv[2];
const quick = mode === "q" || mode === "quick" || mode === "--quick" || mode === "-q";
const config = process.env.CMAKE_BUILD_CONFIG || "Release";

function run(command, args) {
	const result = spawnSync(command, args, {
		cwd: rootDir,
		stdio: "inherit",
		shell: process.platform === "win32",
	});

	if (result.status !== 0) {
		process.exit(result.status || 1);
	}
}

function prepareBuildDir() {
	const relativeBuildDir = path.relative(rootDir, buildDir);

	if (relativeBuildDir.startsWith("..") || path.isAbsolute(relativeBuildDir)) {
		throw new Error("Refusing to clean a build directory outside the project.");
	}

	fs.rmSync(buildDir, { recursive: true, force: true });
	fs.mkdirSync(buildDir, { recursive: true });
}

if (!quick) {
	prepareBuildDir();
	run("cmake", ["-S", ".", "-B", "build", `-DCMAKE_BUILD_TYPE=${config}`]);
	run("cmake", ["--build", "build", "--config", config]);
}

// CMakeLists.txt 定义的原生模块目标是 hls；不存在名为 package 的 CMake target。
run("cmake", ["--build", "build", "--target", "hls", "--config", config]);
