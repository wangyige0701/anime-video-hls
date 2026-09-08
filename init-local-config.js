const fs = require("node:fs");
const path = require("node:path");

const localPath = path.join(__dirname, "CMakeUserPresets.json");
const templatePath = path.join(__dirname, "CMakeUserPresets.json.example");

function initialize() {
	// 初始化只创建个人配置，不安装依赖或启动构建；已有配置由开发者维护，绝不覆盖。
	if (fs.existsSync(localPath)) {
		console.log("CMakeUserPresets.json already exists; left unchanged.");
		return;
	}

	const presets = JSON.parse(fs.readFileSync(templatePath, "utf8"));
	const variables = presets.configurePresets[0].cacheVariables;
	const environmentVariables = {
		FFMPEG_ROOT: "FFMPEG_ROOT",
		CMAKE_C_COMPILER: "CC",
		CMAKE_CXX_COMPILER: "CXX",
		CMAKE_MAKE_PROGRAM: "CMAKE_MAKE_PROGRAM",
	};

	// 环境变量仅作为首次初始化输入；未提供时保留模板，编译器名称由 PATH 解析。
	// CMAKE_MAKE_PROGRAM 缺省时不写入个人配置，由 CMake 查找 Ninja；显式提供时必须指向 Ninja。
	// 编译器字段接受单个可执行文件路径，不接受带参数的 CC/CXX 命令字符串。
	for (const [variable, environmentName] of Object.entries(environmentVariables)) {
		if (process.env[environmentName]) {
			variables[variable] = process.env[environmentName];
		}
	}

	try {
		// 独占创建也保护同时运行的初始化命令；真实写入失败交给顶层报告非零退出码。
		fs.writeFileSync(localPath, `${JSON.stringify(presets, null, "\t")}\n`, { flag: "wx" });
	} catch (error) {
		if (error.code === "EEXIST") {
			console.log("CMakeUserPresets.json already exists; left unchanged.");
			return;
		}
		throw error;
	}
	console.log("Created CMakeUserPresets.json (ignored by Git).");
	console.log("Set FFMPEG_ROOT, check the compiler paths and ensure Ninja is available, then run npm run build.");
}

try {
	initialize();
} catch (error) {
	console.error(`Could not initialize local CMake configuration: ${error.message}`);
	process.exitCode = 1;
}
