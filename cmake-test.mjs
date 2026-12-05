// 原生测试入口：在独立目录 build-test 里配置并运行 GoogleTest 测试。
//
// 与 cmake-build.js 分开是刻意的：发布构建目录 build 里的 hls.node 经常被正在运行的
// Node 进程占用，测试不应该影响它；测试产物也永远不进发布包。
//
// FFMPEG_ROOT / 编译器优先取环境变量，其次读 CMakeUserPresets.json（npm run init:local 生成）。

import { spawnSync } from 'node:child_process';
import { existsSync, readFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.dirname(fileURLToPath(import.meta.url));
const buildDir = path.join(root, 'build-test');

function readPresetConfig() {
	const presetPath = path.join(root, 'CMakeUserPresets.json');
	if (!existsSync(presetPath)) {
		return {};
	}
	try {
		const preset = JSON.parse(readFileSync(presetPath, 'utf8'));
		const local = (preset.configurePresets || []).find((item) => item.name === 'local');
		return local?.cacheVariables || {};
	} catch (error) {
		console.error(`读取 CMakeUserPresets.json 失败：${error.message}`);
		return {};
	}
}

const preset = readPresetConfig();
const ffmpegRoot = process.env.FFMPEG_ROOT || preset.FFMPEG_ROOT;
if (!ffmpegRoot) {
	console.error('缺少 FFMPEG_ROOT：请先执行 npm run init:local，或用 FFMPEG_ROOT 环境变量指定。');
	process.exit(1);
}

const configureArgs = [
	'-S',
	root,
	'-B',
	buildDir,
	'-G',
	'Ninja',
	'-DCMAKE_BUILD_TYPE=Release',
	`-DFFMPEG_ROOT=${ffmpegRoot}`,
	'-DHLS_BUILD_TESTS=ON',
	// 生成编译数据库：.vscode/c_cpp_properties.json 会同时读取 build 与 build-test 两个库，
	// 否则 test/ 下的源码不在任何已知库里，编辑器解析不了 FFmpeg / gtest 头文件。
	'-DCMAKE_EXPORT_COMPILE_COMMANDS=ON',
];

const cc = process.env.CC || preset.CMAKE_C_COMPILER;
const cxx = process.env.CXX || preset.CMAKE_CXX_COMPILER;
if (cc) {
	configureArgs.push(`-DCMAKE_C_COMPILER=${cc}`);
}
if (cxx) {
	configureArgs.push(`-DCMAKE_CXX_COMPILER=${cxx}`);
}

function run(command, args, label) {
	console.log(`\n> ${label}`);
	const result = spawnSync(command, args, { stdio: 'inherit', cwd: root });
	if (result.error) {
		console.error(`${label} 启动失败：${result.error.message}`);
		process.exit(1);
	}
	if (result.status !== 0) {
		process.exit(result.status ?? 1);
	}
}

run('cmake', configureArgs, '配置测试工程（首次会从 GitHub 拉取 GoogleTest）');
run('cmake', ['--build', buildDir, '--parallel'], '编译测试目标');
run('ctest', ['--test-dir', buildDir, '--output-on-failure'], '运行原生测试');
