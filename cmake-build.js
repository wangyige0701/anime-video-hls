const { spawnSync } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

const rootDir = __dirname;
const buildDir = path.join(rootDir, "build");
const mode = process.argv[2];
const quick = mode === "q" || mode === "quick" || mode === "--quick" || mode === "-q";
const config = process.env.CMAKE_BUILD_CONFIG;

function run(command, args) {
	const result = spawnSync(command, args, {
		cwd: rootDir,
		stdio: "inherit",
		shell: process.platform === "win32",
	});

	if (result.error) {
		console.error(`Could not run ${command}: ${result.error.message}`);
	}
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

// 私有路径必须持久保存在 build 之外；缺失时先提示初始化，避免完整构建提前清空缓存。
if (!fs.existsSync(path.join(rootDir, "CMakeUserPresets.json"))) {
	console.error("Missing CMakeUserPresets.json. Run npm run init:local and configure your local paths.");
	process.exit(1);
}

if (!quick) {
	prepareBuildDir();
}

// 快速构建也重新配置以消费个人路径并生成编译数据库，但保留已有对象文件。
// 未显式设置环境变量时遵循 preset 的构建类型；更换编译器或生成器仍需完整构建。
const configureArgs = ["--preset", "local"];
if (config) {
	configureArgs.push(`-DCMAKE_BUILD_TYPE=${config}`);
}
run("cmake", configureArgs);

// 公共 build preset 统一选择 hls 目标，避免完整构建重复执行链接和 DLL 复制。
run("cmake", ["--build", "--preset", "local"]);
