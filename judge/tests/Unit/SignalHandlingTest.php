<?php declare(strict_types=1);

namespace DOMjudge\Tests\Unit;

use DOMjudge\JudgeDaemon;
use PHPUnit\Framework\Attributes\DataProvider;
use PHPUnit\Framework\TestCase;
use ReflectionClass;

class SignalHandlingTest extends TestCase
{
    private JudgeDaemon $daemon;
    /** @var ReflectionClass<JudgeDaemon> */
    private ReflectionClass $reflection;

    protected function setUp(): void
    {
        $this->reflection = new ReflectionClass(JudgeDaemon::class);
        $this->daemon = $this->reflection->newInstanceWithoutConstructor();
    }

    private function isExitSignalled(): bool
    {
        return (bool)$this->reflection->getProperty('exitsignalled')->getValue($this->daemon);
    }

    private function isGracefulExitSignalled(): bool
    {
        return (bool)$this->reflection->getProperty('gracefulexitsignalled')->getValue($this->daemon);
    }

    /**
     * @return array<string, array{0: int}>
     */
    public static function gracefulSignalsProvider(): array
    {
        return [
            'SIGTERM' => [SIGTERM],
            'SIGINT' => [SIGINT],
            'SIGHUP' => [SIGHUP],
            'SIGUSR1' => [SIGUSR1],
        ];
    }

    #[DataProvider('gracefulSignalsProvider')]
    public function testGracefulExitSignals(int $signal): void
    {
        $this->daemon->handleSignal($signal);

        $this->assertTrue($this->isExitSignalled());
        $this->assertTrue($this->isGracefulExitSignalled());
    }

    public function testSigquitTriggersHardExit(): void
    {
        $this->daemon->handleSignal(SIGQUIT);

        $this->assertTrue($this->isExitSignalled());
        $this->assertFalse($this->isGracefulExitSignalled());
    }

    public function testSigquitAfterSigtermEscalatesToHardExit(): void
    {
        $this->daemon->handleSignal(SIGTERM);
        $this->assertTrue($this->isExitSignalled());
        $this->assertTrue($this->isGracefulExitSignalled());

        $this->daemon->handleSignal(SIGQUIT);
        $this->assertTrue($this->isExitSignalled());
        $this->assertFalse($this->isGracefulExitSignalled());
    }
}
