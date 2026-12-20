<?php declare(strict_types=1);

namespace App\Controller\Jury;

use Doctrine\ORM\Query\Expr\Join;
use App\Attribute\ReleaseSessionLock;
use App\Entity\Judging;
use App\Entity\Problem;
use App\Entity\Submission;
use App\Entity\Team;
use App\Service\DOMJudgeService;
use App\Service\StatisticsService;
use App\Twig\TwigExtension;
use Doctrine\ORM\EntityManagerInterface;
use Symfony\Bridge\Doctrine\Attribute\MapEntity;
use Symfony\Bundle\FrameworkBundle\Controller\AbstractController;
use Symfony\Component\HttpFoundation\Response;
use Symfony\Component\HttpKernel\Attribute\MapQueryParameter;
use Symfony\Component\Routing\Attribute\Route;
use Symfony\Component\Security\Http\Attribute\IsGranted;

#[IsGranted('ROLE_JURY')]
#[Route(path: '/jury/analysis')]
class AnalysisController extends AbstractController
{
    private const RESULT_COLORS = [
        'correct'        => '#01df01',
        'wrong-answer'   => 'red',
        'timelimit'      => 'orange',
        'run-error'      => '#ff3399',
        'compiler-error' => 'grey',
        'no-output'      => 'purple',
        'frozen'         => 'blue',
        'output-limit'   => 'black',
        'aborted'        => 'maroon',
    ];

    private const SUBMISSION_RESULT_ORDER = [
        'correct',
        'wrong-answer',
        'timelimit',
        'run-error',
        'compiler-error',
        'no-output',
    ];

    public function __construct(
        private readonly DOMJudgeService $dj,
        private readonly StatisticsService $stats,
        private readonly EntityManagerInterface $em,
        private readonly TwigExtension $twigExtension,
    ) {}

    #[Route(path: '', name: 'analysis_index')]
    #[ReleaseSessionLock]
    public function indexAction(
        #[MapQueryParameter]
        ?string $view = null
    ): Response {
        $em = $this->em;
        $contest = $this->dj->getCurrentContest();

        if ($contest === null) {
            return $this->render('jury/error.html.twig', [
                'error' => 'No contest selected',
            ]);
        }

        $filterKeys = array_keys(StatisticsService::FILTERS);
        $view = $view ?: reset($filterKeys);

        $problems = $this->stats->getContestProblems($contest);
        $teams = $this->stats->getTeams($contest, $view);
        $misc = $this->stats->getMiscContestStatistics($contest, $teams, $view);

        $maxDelayedJudgings = 10;
        $delayedTimeDiff = 5;
        /** @var array<array{'submitid': int, 'judgingid': int, 'submittime': float,
         *                   'timediff': float, 'num_judgings': int}> $delayedJudgings */
        $delayedJudgings = $em->createQueryBuilder()
            ->from(Submission::class, 's')
            ->innerJoin(Judging::class, 'j', Join::WITH, 's.submitid = j.submission')
            ->select('s.externalid as submitexternalid, MIN(j.judgingid) AS judgingid, s.submittime, MIN(j.starttime) - s.submittime AS timediff, COUNT(j.judgingid) AS num_judgings')
            ->andWhere('s.contest = :contest')
            ->setParameter('contest', $contest)
            ->andWhere('s.team IN (:teams)')
            ->setParameter('teams', $teams)
            ->groupBy('s.externalid')
            ->andHaving('timediff > :timediff')
            ->setParameter('timediff', $delayedTimeDiff)
            ->orderBy('timediff', 'DESC')
            ->getQuery()->getResult();

        $langAttempted = [];
        foreach ($misc['language_stats']['total_submissions'] as $lang => $count) {
            $langAttempted[] = ['label' => $lang, 'value' => $count];
        }
        $langAccepted = [];
        foreach ($misc['language_stats']['total_solutions'] as $lang => $count) {
            $langAccepted[] = ['label' => $lang, 'value' => $count];
        }
        $probAttempted = [];
        $probAccepted = [];
        foreach ($problems as $prob) {
            $externalId = $prob->getExternalId();
            $probAttempted[] = [
                'label' => $prob->getShortname(),
                'value' => count($misc['problem_stats']['teams_attempted'][$externalId] ?? []),
            ];
            $probAccepted[] = [
                'label' => $prob->getShortname(),
                'value' => count($misc['problem_stats']['teams_solved'][$externalId] ?? []),
            ];
        }
        $submissionStats = [];
        foreach (self::SUBMISSION_RESULT_ORDER as $result) {
            $submissionStats[] = [
                'key' => $result,
                'color' => self::RESULT_COLORS[$result],
                'values' => [],
            ];
        }
        $submissionItems = [];
        foreach ($misc['submissions'] as $submission) {
            $submissionItems[] = [
                'result' => $submission->getResult(),
                'submittime' => $submission->getSubmittime(),
            ];
        }

        return $this->render('jury/analysis/contest_overview.html.twig', [
            'contest' => $contest,
            'problems' => $problems,
            'teams' => $teams,
            'submissions' => $misc['submissions'],
            'delayed_judgings' => [
                'data' => array_slice($delayedJudgings, 0, $maxDelayedJudgings),
                'overflow' => count($delayedJudgings) - $maxDelayedJudgings,
                'delay' => $delayedTimeDiff,
            ],
            'misc' => $misc,
            'filters' => StatisticsService::FILTERS,
            'view' => $view,
            'chartData' => [
                'languageStats' => [
                    ['key' => 'Attempted', 'color' => 'red', 'values' => $langAttempted],
                    ['key' => 'Accepted', 'color' => 'green', 'values' => $langAccepted],
                ],
                'problemStats' => [
                    ['key' => 'Attempted', 'color' => 'red', 'values' => $probAttempted],
                    ['key' => 'Accepted', 'color' => 'green', 'values' => $probAccepted],
                ],
                'submissionStats' => $submissionStats,
                'contestStartTime' => $contest->getStarttime(),
                'contestDurationSeconds' => (int)ceil($contest->getEndtime() - $contest->getStarttime()),
                'submissions' => $submissionItems,
            ],
        ]);
    }

    #[Route(path: '/team/{team}', name: 'analysis_team')]
    #[ReleaseSessionLock]
    public function teamAction(
        #[MapEntity(mapping: ['team' => 'externalid'])]
        Team $team,
    ): Response {
        $contest = $this->dj->getCurrentContest();

        if ($contest === null) {
            return $this->render('jury/error.html.twig', [
                'error' => 'No contest selected',
            ]);
        }

        $stats = $this->stats->getTeamStats($contest, $team);

        $problemCharts = [];
        foreach ($stats['problems'] as $problem) {
            $values = [];
            foreach ($stats['judgings'] as $j) {
                if (!$j->getResult() || $j->getSubmission()->getProblem() !== $problem) {
                    continue;
                }
                $submission = $j->getSubmission();
                $firstFile = $submission->getFiles()->first();
                $values[] = [
                    'id' => $j->getJudgingid(),
                    'label' => 'j' . $j->getJudgingid(),
                    'value' => $j->getMaxRuntime(),
                    'valid' => $j->getValid(),
                    'submittime' => $this->twigExtension->printtime($submission->getSubmittime(), null, $submission->getContest()),
                    'color' => self::RESULT_COLORS[$j->getResult()] ?? 'grey',
                    'firstfile' => $firstFile ? $firstFile->getFilename() : '',
                ];
            }
            $problemCharts[] = [
                'probid' => $problem->getProbid(),
                'timelimit' => $problem->getTimelimit(),
                'values' => $values,
            ];
        }

        $judgingResults = [];
        foreach ($stats['results'] as $result => $count) {
            $judgingResults[] = [
                'label' => $result,
                'value' => $count,
                'color' => self::RESULT_COLORS[$result] ?? 'grey',
            ];
        }

        $submissionStats = [];
        foreach (self::SUBMISSION_RESULT_ORDER as $result) {
            // TODO: make sure these are actually ordered by submittime and in the same contest.
            $points = [[0, 0]];
            $count = 0;
            foreach ($stats['submissions'] as $submission) {
                if (!$submission->getResult()) {
                    continue;
                }
                if ($submission->getResult() === $result) {
                    $count++;
                }
                $points[] = [($submission->getSubmittime() - $contest->getStarttime()) / 60.0, $count];
            }
            $submissionStats[] = [
                'key' => $result,
                'color' => self::RESULT_COLORS[$result],
                'values' => $points,
            ];
        }

        $stats['chartData'] = [
            'problems' => $problemCharts,
            'judgingUrlTemplate' => $this->generateUrl('jury_submission_by_judging', ['jid' => '_JUDGING_ID_']),
            'judgingResults' => $judgingResults,
            'submissionStats' => $submissionStats,
            'contestDurationMinutes' => ($contest->getEndtime() - $contest->getStarttime()) / 60,
            'submissionsCount' => count($stats['submissions']),
        ];

        return $this->render('jury/analysis/team.html.twig', $stats);
    }

    #[Route(path: '/problem/{probid}', name: 'analysis_problem')]
    #[ReleaseSessionLock]
    public function problemAction(
        #[MapEntity(mapping: ['probid' => 'externalid'])]
        Problem $problem,
        #[MapQueryParameter]
        ?string $view = null
    ): Response {
        $contest = $this->dj->getCurrentContest();

        if ($contest === null) {
            return $this->render('jury/error.html.twig', [
                'error' => 'No contest selected',
            ]);
        }

        $filterKeys = array_keys(StatisticsService::FILTERS);
        $view = $view ?: reset($filterKeys);

        $stats = $this->stats->getProblemStats($contest, $problem, $view);

        $runMaxTimes = [];
        foreach ($stats['judgings'] as $j) {
            $submission = $j->getSubmission();
            $firstFile = $submission->getFiles()->first();
            $runMaxTimes[] = [
                'id' => $j->getJudgingid(),
                'label' => 'j' . $j->getJudgingid(),
                'value' => $j->getMaxRuntime(),
                'team' => $submission->getTeam()->getName(),
                'submittime' => $this->twigExtension->printtime($submission->getSubmittime(), null, $submission->getContest()),
                'color' => self::RESULT_COLORS[$j->getResult()] ?? 'grey',
                'firstfile' => $firstFile ? $firstFile->getFilename() : '',
            ];
        }

        $judgingResults = [];
        foreach ($stats['results'] as $result => $count) {
            $judgingResults[] = [
                'label' => $result,
                'value' => $count,
                'color' => self::RESULT_COLORS[$result] ?? 'grey',
            ];
        }

        $submissionStats = [];
        foreach (self::SUBMISSION_RESULT_ORDER as $result) {
            $submissionStats[] = [
                'key' => $result,
                'color' => self::RESULT_COLORS[$result],
                'values' => [],
            ];
        }

        $submissionItems = [];
        foreach ($stats['submissions'] as $submission) {
            $submissionItems[] = [
                'result' => $submission->getResult(),
                'submittime' => $submission->getSubmittime(),
            ];
        }

        $stats['chartData'] = [
            'runMaxTimes' => $runMaxTimes,
            'timelimit' => $stats['timelimit'],
            'judgingUrlTemplate' => $this->generateUrl('jury_submission_by_judging', ['jid' => '_JUDGING_ID_']),
            'judgingResults' => $judgingResults,
            'submissionStats' => $submissionStats,
            'contestStartTime' => $contest->getStarttime(),
            'contestDurationSeconds' => (int)ceil($contest->getEndtime() - $contest->getStarttime()),
            'submissions' => $submissionItems,
        ];

        return $this->render('jury/analysis/problem.html.twig', $stats);
    }

    #[Route(path: '/languages', name: 'analysis_languages')]
    #[ReleaseSessionLock]
    public function languagesAction(
        #[MapQueryParameter]
        ?string $view = null
    ): Response {
        $contest = $this->dj->getCurrentContest();

        if ($contest === null) {
            return $this->render('jury/error.html.twig', [
                'error' => 'No contest selected',
            ]);
        }

        $filterKeys = array_keys(StatisticsService::FILTERS);
        $view = $view ?: reset($filterKeys);

        return $this->render('jury/analysis/languages.html.twig',
            $this->stats->getLanguagesStats($contest, $view)
        );
    }
}
