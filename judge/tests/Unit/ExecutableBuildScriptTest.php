<?php declare(strict_types=1);

namespace DOMjudge\Tests\Unit;

use DOMjudge\JudgeDaemon;
use PHPUnit\Framework\TestCase;
use ReflectionClass;
use ReflectionMethod;

class ExecutableBuildScriptTest extends TestCase
{
    private ?JudgeDaemon $daemon = null;
    private ?ReflectionMethod $method = null;
    private string $tempDir;

    protected function setUp(): void
    {
        $reflection = new ReflectionClass(JudgeDaemon::class);
        $this->daemon = $reflection->newInstanceWithoutConstructor();
        $this->method = $reflection->getMethod('generateExecutableBuildScript');

        $this->tempDir = sys_get_temp_dir() . '/domjudge-test-' . uniqid();
        mkdir($this->tempDir, 0755, true);
    }

    protected function tearDown(): void
    {
        if (is_dir($this->tempDir)) {
            exec('rm -rf ' . escapeshellarg($this->tempDir));
        }
    }

    private function generateBuildScript(string $lang, string $sourceFile): ?string
    {
        return $this->method->invoke($this->daemon, $lang, $sourceFile);
    }

    public function testCAndCppPrefixRelativePath(): void
    {
        $cScript = $this->generateBuildScript('c', '-Wl,--evil.c');
        $this->assertStringContainsString("gcc -Wall -O2 -std=gnu11 './-Wl,--evil.c' -o run -lm\n", $cScript);

        $cppScript = $this->generateBuildScript('cpp', '-Wl,--evil.cpp');
        $this->assertStringContainsString("g++ -Wall -O2 -std=gnu++20 './-Wl,--evil.cpp' -o run\n", $cppScript);
    }

    public function testPythonQuotesSpecialFilenameInBuildAndRun(): void
    {
        $marker = $this->tempDir . '/pwned';
        $filename = "test'$(touch pwned);a b.py";
        file_put_contents($this->tempDir . '/' . $filename, "import sys\nprint('ok:' + sys.argv[1])\n");

        $buildPath = $this->tempDir . '/build';
        file_put_contents($buildPath, $this->generateBuildScript('py', $filename));
        chmod($buildPath, 0755);

        $output = [];
        $rc = 0;
        exec('cd ' . escapeshellarg($this->tempDir) . ' && ./build 2>&1', $output, $rc);
        $this->assertSame(0, $rc, implode("\n", $output));
        $this->assertFileDoesNotExist($marker);

        $output = [];
        exec('cd ' . escapeshellarg($this->tempDir) . ' && ./run arg1 2>&1', $output, $rc);
        $this->assertSame(0, $rc, implode("\n", $output));
        $this->assertSame(['ok:arg1'], $output);
        $this->assertFileDoesNotExist($marker);
    }

    public function testJavaQuotesMainClassInBuildAndRun(): void
    {
        $marker = $this->tempDir . '/pwned';
        $filename = "Main'$(touch pwned);x.java";
        $expectedClass = "Main'$(touch pwned);x";

        $binDir = $this->tempDir . '/bin';
        mkdir($binDir);
        file_put_contents($binDir . '/javac', "#!/bin/sh\nprintf '%s\\n' \"\$@\" > javac.args\n");
        file_put_contents($binDir . '/java', "#!/bin/sh\nprintf '%s\\n' \"\$@\"\n");
        chmod($binDir . '/javac', 0755);
        chmod($binDir . '/java', 0755);

        $buildPath = $this->tempDir . '/build';
        file_put_contents($buildPath, $this->generateBuildScript('java', $filename));
        chmod($buildPath, 0755);

        $envPath = 'PATH=' . escapeshellarg($binDir . ':' . getenv('PATH'));
        $output = [];
        $rc = 0;
        exec('cd ' . escapeshellarg($this->tempDir) . " && $envPath ./build 2>&1", $output, $rc);
        $this->assertSame(0, $rc, implode("\n", $output));
        $this->assertFileDoesNotExist($marker);
        $this->assertSame(['-cp', '.', '-d', '.', './' . $filename], file($this->tempDir . '/javac.args', FILE_IGNORE_NEW_LINES));

        $output = [];
        exec('cd ' . escapeshellarg($this->tempDir) . " && $envPath ./run arg1 2>&1", $output, $rc);
        $this->assertSame(0, $rc, implode("\n", $output));
        $this->assertSame(['-cp', '.', $expectedClass, 'arg1'], $output);
        $this->assertFileDoesNotExist($marker);
    }

    public function testJavaRejectsOptionLikeMainClass(): void
    {
        $this->assertNull($this->generateBuildScript('java', '-version.java'));
        $this->assertNull($this->generateBuildScript('java', '@argfile.java'));
    }
}
