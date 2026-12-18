<?php declare(strict_types=1);

namespace DOMjudge\Tests\Unit;

use DOMjudge\JudgeDaemon;
use PHPUnit\Framework\TestCase;
use ReflectionClass;
use ReflectionMethod;

class ScoreNormalizationTest extends TestCase
{
    private JudgeDaemon $daemon;
    private ReflectionMethod $normalizeScore;

    protected function setUp(): void
    {
        $reflection = new ReflectionClass(JudgeDaemon::class);
        $this->daemon = $reflection->newInstanceWithoutConstructor();
        $this->normalizeScore = $reflection->getMethod('normalizeScore');
    }

    /**
     * @return array<string, array{0: string, 1: ?string}>
     */
    public static function scoreProvider(): array
    {
        return [
            'plain decimal' => ['12.345', '12.345'],
            'positive exponent' => ['1.5e3', '1500.000000000'],
            'negative exponent' => ['1e-3', '0.001000000'],
            'leading dot scientific' => ['.5e3', '500.000000000'],
            'leading zeros with large exponent' => ['0.0000000001e20', '10000000000.000000000'],
            'zero with huge exponent' => ['0.0e999999999', '0.000000000'],
            'negative within scale' => ['-1e-9', '-0.000000001'],
            'underflow truncates to zero' => ['-1e-10', '0.000000000'],
            'huge negative exponent underflows to zero' => ['1e-999999999999999999999', '0.000000000'],
            'max DECIMAL(32, 9) integer digits' => ['9.999999999e22', '99999999990000000000000.000000000'],
            'overflows DECIMAL(32, 9)' => ['1e23', null],
            'int64 overflow positive exponent' => ['1e999999999999999999999', null],
        ];
    }

    /**
     * @dataProvider scoreProvider
     */
    public function testNormalizeScore(string $input, ?string $expected): void
    {
        $this->assertSame($expected, $this->normalizeScore->invoke($this->daemon, $input));
    }
}
