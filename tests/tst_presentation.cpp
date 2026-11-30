#include <QGuiApplication>
#include <QFile>
#include <QJsonArray>
#include <QPointer>
#include <QQuickWindow>
#include <QSet>
#include <QScreen>
#include <QtTest>

#include <algorithm>

#include "testrunner.h"
#include "omarchytheme.h"
#include "presentation.h"
#include "renderhost.h"

// Suite for src/presentation.h. Windows, DBus and the web engine are not
// testable from here, so what is covered is the logic underneath them: where
// the talk is, how the keys move it, and which output each window belongs on.
class PresentationTest : public QObject {
    Q_OBJECT

private:
    // A deck in the shape of docs/renderer-contract.md §1. One entry per slide:
    // its recall binding, empty when unbound. Slides listed in `skipped` are
    // `--- {q, skip}` — poppable, but out of the linear flow.
    static QJsonObject deck(const QStringList &recallKeys, const QList<int> &skipped = {}) {
        QJsonArray slides;
        int flowIndex = 0;
        for (int i = 0; i < recallKeys.size(); ++i) {
            const bool skip = skipped.contains(i);
            slides.append(QJsonObject{
                {QStringLiteral("index"), skip ? -1 : flowIndex++},
                {QStringLiteral("markdown"), QStringLiteral("# Slide %1").arg(i + 1)},
                {QStringLiteral("recallKey"), recallKeys.at(i)},
                {QStringLiteral("skip"), skip}});
        }
        return QJsonObject{{QStringLiteral("mode"), QStringLiteral("present")},
                           {QStringLiteral("slides"), slides}};
    }

    static QJsonObject plainDeck(int slideCount) {
        return deck(QStringList(slideCount, QString()));
    }

    // Presentation re-places its windows on QGuiApplication's screen signals.
    // Those come from the platform plugin, so a test asks for the same work by
    // emitting one of them through the meta-object.
    static QString presenterWindowSource() {
        const QByteArray relative = QByteArrayLiteral("../src/PresenterWindow.qml");
        QFile file(QFINDTESTDATA(relative.constData()));
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
            return {};
        return QString::fromUtf8(file.readAll());
    }

    static bool reassignOutputs() {
        return QMetaObject::invokeMethod(qApp, "primaryScreenChanged",
                                         Q_ARG(QScreen *, QGuiApplication::primaryScreen()));
    }

    static QJsonObject contentDeck(const QStringList &markdown) {
        QJsonArray slides;
        for (int index = 0; index < markdown.size(); ++index) {
            slides.append(QJsonObject{{QStringLiteral("index"), index},
                                      {QStringLiteral("markdown"), markdown.at(index)},
                                      {QStringLiteral("recallKey"), QString()},
                                      {QStringLiteral("skip"), false}});
        }
        return QJsonObject{{QStringLiteral("mode"), QStringLiteral("present")},
                           {QStringLiteral("slides"), slides}};
    }

    static PresentationOutput output(const QString &name, bool primary = false) {
        return PresentationOutput{name, primary};
    }

private slots:
    // --- Desktop holds (spec §5.3 and §11) --------------------------------

    void environmentSettings_data() {
        QTest::addColumn<bool>("inhibitIdle");
        QTest::addColumn<bool>("doNotDisturb");
        QTest::addColumn<QStringList>("started");
        QTest::addColumn<QStringList>("stopped");

        QTest::newRow("neither") << false << false << QStringList{} << QStringList{};
        QTest::newRow("idle-only")
            << true << false
            << QStringList{QStringLiteral("idle:on")}
            << QStringList{QStringLiteral("idle:on"), QStringLiteral("idle:off")};
        QTest::newRow("dnd-only")
            << false << true
            << QStringList{QStringLiteral("dnd:on")}
            << QStringList{QStringLiteral("dnd:on"), QStringLiteral("dnd:off")};
        QTest::newRow("both")
            << true << true
            << QStringList{QStringLiteral("idle:on"), QStringLiteral("dnd:on")}
            << QStringList{QStringLiteral("idle:on"), QStringLiteral("dnd:on"),
                           QStringLiteral("dnd:off"), QStringLiteral("idle:off")};
    }

    void environmentSettings() {
        QFETCH(bool, inhibitIdle);
        QFETCH(bool, doNotDisturb);
        QFETCH(QStringList, started);
        QFETCH(QStringList, stopped);

        QStringList actions;
        PresentationEnvironmentControl control(
            [&actions](bool on) {
                actions.append(QStringLiteral("idle:%1").arg(on ? QStringLiteral("on")
                                                               : QStringLiteral("off")));
            },
            [&actions](bool on) {
                actions.append(QStringLiteral("dnd:%1").arg(on ? QStringLiteral("on")
                                                              : QStringLiteral("off")));
            });
        control.setPreferences(inhibitIdle, doNotDisturb);
        QCOMPARE(control.inhibitIdleEnabled(), inhibitIdle);
        QCOMPARE(control.doNotDisturbEnabled(), doNotDisturb);

        control.start();
        control.start();
        QVERIFY(control.active());
        QCOMPARE(actions, started);

        control.stop();
        control.stop();
        QVERIFY(!control.active());
        QCOMPARE(actions, stopped);
    }

    void environmentHoldsCleanUpOnDestruction() {
        QStringList actions;
        {
            PresentationEnvironmentControl control(
                [&actions](bool on) {
                    actions.append(on ? QStringLiteral("idle:on")
                                      : QStringLiteral("idle:off"));
                },
                [&actions](bool on) {
                    actions.append(on ? QStringLiteral("dnd:on")
                                      : QStringLiteral("dnd:off"));
                });
            control.start();
        }
        QCOMPARE(actions,
                 QStringList({QStringLiteral("idle:on"), QStringLiteral("dnd:on"),
                              QStringLiteral("dnd:off"), QStringLiteral("idle:off")}));
    }

    // --- Monitors (spec §5.1) ---------------------------------------------

    void noOutputsAssignsNothing() {
        const MonitorAssignment assignment = assignOutputs({});
        QVERIFY(assignment.isEmpty());
        QVERIFY(!assignment.sharedOutput());
        QCOMPARE(assignment.audience, -1);
        QCOMPARE(assignment.presenter, -1);
    }

    void oneOutputIsShared() {
        const MonitorAssignment assignment = assignOutputs({output("eDP-1", true)});
        QVERIFY(!assignment.isEmpty());
        QVERIFY(assignment.sharedOutput());
        QCOMPARE(assignment.audience, 0);
        QCOMPARE(assignment.presenter, 0);
    }

    void audienceTakesTheNonPrimaryOutput() {
        const MonitorAssignment assignment =
            assignOutputs({output("eDP-1", true), output("HDMI-A-1")});
        QCOMPARE(assignment.audience, 1);
        QCOMPARE(assignment.presenter, 0);
        QVERIFY(!assignment.sharedOutput());
    }

    void audienceTakesTheNonPrimaryOutputWhicheverWayRound() {
        const MonitorAssignment assignment =
            assignOutputs({output("HDMI-A-1"), output("eDP-1", true)});
        QCOMPARE(assignment.audience, 0);
        QCOMPARE(assignment.presenter, 1);
    }

    void aThirdOutputIsLeftAlone() {
        const MonitorAssignment assignment = assignOutputs(
            {output("HDMI-A-1"), output("eDP-1", true), output("DP-2")});
        QCOMPARE(assignment.audience, 0);
        QCOMPARE(assignment.presenter, 1);
    }

    void withNoPrimaryTheFirstOutputHoldsThePresenter() {
        const MonitorAssignment assignment =
            assignOutputs({output("HDMI-A-1"), output("HDMI-A-2")});
        QCOMPARE(assignment.presenter, 0);
        QCOMPARE(assignment.audience, 1);
    }

    // --- Navigation (spec §5.2) -------------------------------------------

    void nextStepsFragmentsBeforeSlides() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));
        // Three reveals means four positions: none shown, then one, two, three.
        // render.js counts fragment *elements*, so the last one has to be
        // reachable before the slide turns, or its final list item is never
        // seen (spec §4.6).
        navigator.noteFragmentCount(0, 3);

        for (int fragment = 1; fragment <= 3; ++fragment) {
            QVERIFY(navigator.next());
            QCOMPARE(navigator.slideIndex(), 0);
            QCOMPARE(navigator.fragment(), fragment);
        }

        QVERIFY(navigator.next());
        QCOMPARE(navigator.slideIndex(), 1);
        QCOMPARE(navigator.fragment(), 0);
    }

    void everyListItemIsReachableBeforeTheSlideTurns() {
        // The welcome deck's "Progressive Disclosure" slide: five list items,
        // one of them nested. Live verification caught the slide advancing on
        // the fifth press, so the fifth item never appeared.
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(2));
        navigator.noteFragmentCount(0, 5);

        QCOMPARE(navigator.fragment(), 0);
        for (int revealed = 1; revealed <= 5; ++revealed) {
            QVERIFY(navigator.next());
            QCOMPARE(navigator.slideIndex(), 0);
            QCOMPARE(navigator.fragment(), revealed);
        }
        QVERIFY(navigator.next());
        QCOMPARE(navigator.slideIndex(), 1);
    }

    void nextStopsAtTheEndOfTheDeck() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(2));
        QVERIFY(navigator.next());
        QCOMPARE(navigator.slideIndex(), 1);
        QVERIFY(!navigator.next());
        QCOMPARE(navigator.slideIndex(), 1);
        QCOMPARE(navigator.fragment(), 0);
    }

    void previousStopsAtTheStartOfTheDeck() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(2));
        QVERIFY(!navigator.previous());
        QCOMPARE(navigator.slideIndex(), 0);
    }

    void previousUndoesTheLastStepForward() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));
        navigator.noteFragmentCount(0, 3);
        navigator.next();
        navigator.next();
        navigator.next();
        navigator.next();  // onto slide 1
        QCOMPARE(navigator.slideIndex(), 1);

        QVERIFY(navigator.previous());
        QCOMPARE(navigator.slideIndex(), 0);
        // Everything revealed, which is the undo of the step that left it.
        QCOMPARE(navigator.fragment(), 3);
    }

    void steppingBackOntoAnUnseenSlideWaitsForItsFragmentCount() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(4));
        navigator.gotoSlide(2);

        QVERIFY(navigator.previous());
        QCOMPARE(navigator.slideIndex(), 1);
        // Nothing has told us how many fragments slide 1 has yet.
        QCOMPARE(navigator.fragment(), 0);

        navigator.noteFragmentCount(1, 4);
        QCOMPARE(navigator.fragment(), 4);
    }

    void aReportedFragmentCountNeverStrandsUsPastTheEnd() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(2));
        navigator.noteFragmentCount(0, 4);
        navigator.next();
        navigator.next();
        navigator.next();
        QCOMPARE(navigator.fragment(), 3);

        // The slide was edited down to two reveals while we sat on it.
        navigator.noteFragmentCount(0, 2);
        QCOMPARE(navigator.fragment(), 2);
    }

    void gotoSlideClampsAndResetsFragments() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));
        navigator.noteFragmentCount(0, 3);
        navigator.next();

        QVERIFY(navigator.gotoSlide(99));
        QCOMPARE(navigator.slideIndex(), 2);
        QCOMPARE(navigator.fragment(), 0);
        QVERIFY(navigator.gotoSlide(-5));
        QCOMPARE(navigator.slideIndex(), 0);
        QCOMPARE(navigator.fragment(), 0);
        QVERIFY(!navigator.gotoSlide(0));  // already there
    }

    void skippedSlidesLeaveTheFlowButKeepTheirBinding() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QStringLiteral("q"), QString()}, {1}));

        QCOMPARE(navigator.slideCount(), 2);
        QCOMPARE(navigator.recallKeys(), QStringList{QStringLiteral("q")});
        QVERIFY(navigator.isRecallKey(QStringLiteral("q")));
    }

    void aShorterDeckClampsThePosition() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(5));
        navigator.gotoSlide(4);

        navigator.setDeck(plainDeck(2));
        QCOMPARE(navigator.slideCount(), 2);
        QCOMPARE(navigator.slideIndex(), 1);
    }

    void insertingBeforeTheCurrentSlideKeepsItsContentAndState() {
        const QStringList original{QStringLiteral("# One\n"), QStringLiteral("# Two\n"),
                                   QStringLiteral("# Keep this slide\n"),
                                   QStringLiteral("# Four\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(2);
        navigator.noteFragmentCount(2, 3);
        navigator.next();
        navigator.next();
        navigator.setScrollFraction(0.42);

        QStringList edited = original;
        edited.insert(1, QStringLiteral("# Inserted\n"));
        navigator.setDeck(contentDeck(edited));

        QCOMPARE(navigator.slideCount(), 5);
        QCOMPARE(navigator.slideIndex(), 3);
        QCOMPARE(navigator.fragment(), 2);
        QCOMPARE(navigator.scrollFraction(), 0.42);

        // The remapped scroll memory remains with this slide after leaving it.
        navigator.gotoSlide(0);
        navigator.gotoSlide(3);
        QCOMPARE(navigator.scrollFraction(), 0.42);
    }

    void deletingBeforeTheCurrentSlideKeepsItsContent() {
        const QStringList original{QStringLiteral("# One\n"), QStringLiteral("# Two\n"),
                                   QStringLiteral("# Three\n"),
                                   QStringLiteral("# Keep this slide\n"),
                                   QStringLiteral("# Five\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(3);

        QStringList edited = original;
        edited.removeAt(1);
        navigator.setDeck(contentDeck(edited));

        QCOMPARE(navigator.slideCount(), 4);
        QCOMPARE(navigator.slideIndex(), 2);
    }

    void deletingTheActiveDuplicateUsesTheClampFallback() {
        const QString duplicate = QStringLiteral("# Duplicate\n");
        const QStringList original{QStringLiteral("# Before\n"), duplicate, duplicate,
                                   QStringLiteral("# After\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(2);
        navigator.setScrollFraction(0.67);
        navigator.gotoSlide(1);
        navigator.noteFragmentCount(1, 4);
        navigator.next();
        navigator.next();
        navigator.setScrollFraction(0.23);

        QStringList edited = original;
        edited.removeAt(1);
        navigator.setDeck(contentDeck(edited));

        QCOMPARE(navigator.slideCount(), 3);
        QCOMPARE(navigator.slideIndex(), 1);
        QCOMPARE(navigator.fragment(), 0);
        QCOMPARE(navigator.scrollFraction(), 0.67);

        navigator.gotoSlide(0);
        navigator.gotoSlide(1);
        QCOMPARE(navigator.scrollFraction(), 0.67);
    }

    void insertingAnIdenticalSlideBeforeTheCurrentOneNearTheEndUsesClampFallback() {
        const QString duplicate = QStringLiteral("# Duplicate\n");
        const QStringList original{QStringLiteral("# One\n"),
                                   QStringLiteral("# Anchor\n"), duplicate,
                                   QStringLiteral("# End\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(2);
        navigator.noteFragmentCount(2, 4);
        navigator.next();
        navigator.next();
        navigator.setScrollFraction(0.42);

        QStringList edited = original;
        edited.insert(2, duplicate);
        navigator.setDeck(contentDeck(edited));

        // Inserting before or after identical adjacent text has the same
        // source result. The stable rule is the documented clamp fallback.
        QCOMPARE(navigator.slideIndex(), 2);
        QCOMPARE(navigator.fragment(), 0);
        QCOMPARE(navigator.scrollFraction(), 0.0);
    }

    void deletingTheCurrentSlideKeepsTheFallbackSlideScroll() {
        const QStringList original{QStringLiteral("# One\n"),
                                   QStringLiteral("# Delete this slide\n"),
                                   QStringLiteral("# Fallback slide\n"),
                                   QStringLiteral("# Four\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(2);
        navigator.setScrollFraction(0.67);
        navigator.gotoSlide(1);
        navigator.setScrollFraction(0.23);

        QStringList edited = original;
        edited.removeAt(1);
        navigator.setDeck(contentDeck(edited));

        QCOMPARE(navigator.slideIndex(), 1);
        QCOMPARE(navigator.scrollFraction(), 0.67);

        navigator.gotoSlide(0);
        navigator.gotoSlide(1);
        QCOMPARE(navigator.scrollFraction(), 0.67);
    }

    void changingTheCurrentSlideFallsBackToItsClampedPosition() {
        const QStringList original{QStringLiteral("# One\n"), QStringLiteral("# Two\n"),
                                   QStringLiteral("# Current before edit\n"),
                                   QStringLiteral("# Four\n")};
        DeckNavigator navigator;
        navigator.setDeck(contentDeck(original));
        navigator.gotoSlide(2);
        navigator.noteFragmentCount(2, 3);
        navigator.next();

        QStringList edited = original;
        edited.insert(0, QStringLiteral("# Inserted\n"));
        edited[3] = QStringLiteral("# Current after edit\n");
        navigator.setDeck(contentDeck(edited));

        // Current content changed, so the documented fallback is the same
        // numeric position, clamped to the new flow, with no stale fragments.
        QCOMPARE(navigator.slideIndex(), 2);
        QCOMPARE(navigator.fragment(), 0);
    }

    // --- Jump to a slide number (spec §5.2) -------------------------------

    void digitsThenEnterJumpToTheSlideNumber() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(20));

        QVERIFY(navigator.appendJumpDigit(QStringLiteral("1")));
        QVERIFY(navigator.appendJumpDigit(QStringLiteral("2")));
        QCOMPARE(navigator.jumpBuffer(), QStringLiteral("12"));
        QVERIFY(navigator.jumpPending());

        QVERIFY(navigator.commitJump());
        QCOMPARE(navigator.slideIndex(), 11);
        QVERIFY(!navigator.jumpPending());
    }

    void aJumpPastTheEndLandsOnTheLastSlide() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));

        navigator.appendJumpDigit(QStringLiteral("9"));
        navigator.appendJumpDigit(QStringLiteral("9"));
        QVERIFY(navigator.commitJump());
        QCOMPARE(navigator.slideIndex(), 2);
    }

    void aJumpBeforeTheStartLandsOnTheFirstSlide() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));
        navigator.gotoSlide(2);

        navigator.appendJumpDigit(QStringLiteral("0"));
        QVERIFY(navigator.commitJump());
        QCOMPARE(navigator.slideIndex(), 0);
    }

    void onlyDigitsGoIntoTheJumpBuffer() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));

        QVERIFY(!navigator.appendJumpDigit(QStringLiteral("x")));
        QVERIFY(!navigator.appendJumpDigit(QStringLiteral("12")));
        QVERIFY(!navigator.appendJumpDigit(QString()));
        QVERIFY(navigator.jumpBuffer().isEmpty());
        QVERIFY(!navigator.commitJump());
    }

    void aClearedJumpBufferCommitsNothing() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(9));
        navigator.appendJumpDigit(QStringLiteral("7"));
        navigator.clearJump();

        QVERIFY(!navigator.commitJump());
        QCOMPARE(navigator.slideIndex(), 0);
    }

    void aBoundDigitIsTheBindingUntilSomethingIsTyped() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QStringLiteral("1"), QString(), QString()}));

        // `1` is a recall key, so it never starts a jump...
        QVERIFY(!navigator.appendJumpDigit(QStringLiteral("1")));
        // ...but a leading zero gets you to slide 1 anyway.
        QVERIFY(navigator.appendJumpDigit(QStringLiteral("0")));
        QVERIFY(navigator.appendJumpDigit(QStringLiteral("1")));
        QVERIFY(navigator.commitJump());
        QCOMPARE(navigator.slideIndex(), 0);
    }

    // --- Recall overlays (spec §4.9) --------------------------------------

    void recallReturnsToExactlyWhereYouWere() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QString(), QStringLiteral("q"), QString()}));
        navigator.gotoSlide(1);
        navigator.noteFragmentCount(1, 3);
        navigator.next();
        navigator.setScrollFraction(0.42);
        const DeckPosition before = navigator.position();

        QVERIFY(navigator.showRecall(QStringLiteral("q")));
        QCOMPARE(navigator.recall(), QStringLiteral("q"));

        QVERIFY(navigator.hideRecall());
        QVERIFY(navigator.recall().isEmpty());
        QCOMPARE(navigator.position().slideIndex, before.slideIndex);
        QCOMPARE(navigator.position().fragment, before.fragment);
        QCOMPARE(navigator.position().scrollFraction, before.scrollFraction);
    }

    void switchingOverlaysStillReturnsToTheSlideUnderneath() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QStringLiteral("q"), QStringLiteral("x")}));
        navigator.gotoSlide(0);

        navigator.showRecall(QStringLiteral("q"));
        navigator.showRecall(QStringLiteral("x"));
        QCOMPARE(navigator.recall(), QStringLiteral("x"));

        navigator.hideRecall();
        QCOMPARE(navigator.slideIndex(), 0);
    }

    void unboundKeysShowNothing() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QStringLiteral("q")}));

        QVERIFY(!navigator.showRecall(QStringLiteral("z")));
        QVERIFY(navigator.recall().isEmpty());
        QVERIFY(!navigator.hideRecall());
    }

    void anEditThatDropsTheBindingDropsTheOverlay() {
        DeckNavigator navigator;
        navigator.setDeck(deck({QString(), QStringLiteral("q")}));
        navigator.showRecall(QStringLiteral("q"));

        navigator.setDeck(plainDeck(2));
        QVERIFY(navigator.recall().isEmpty());
    }

    // --- Scroll memory (spec §4.7) ----------------------------------------

    void scrollIsRememberedPerSlide() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(3));

        navigator.setScrollFraction(0.3);
        navigator.gotoSlide(1);
        QCOMPARE(navigator.scrollFraction(), 0.0);

        navigator.setScrollFraction(0.7);
        navigator.gotoSlide(0);
        QCOMPARE(navigator.scrollFraction(), 0.3);
        navigator.gotoSlide(1);
        QCOMPARE(navigator.scrollFraction(), 0.7);
    }

    void scrollIsClampedToTheSlide() {
        DeckNavigator navigator;
        navigator.setDeck(plainDeck(2));

        navigator.setScrollFraction(4.0);
        QCOMPARE(navigator.scrollFraction(), 1.0);
        navigator.setScrollFraction(-1.0);
        QCOMPARE(navigator.scrollFraction(), 0.0);
    }

    // --- Keys, through the object both windows talk to (spec §5.2) --------

    void arrowsAndHomeEndMoveTheDeck() {
        Presentation presentation;
        presentation.setDeck(plainDeck(4));

        QVERIFY(presentation.handleKey(Qt::Key_Right, Qt::NoModifier, QStringLiteral("")));
        QCOMPARE(presentation.slideIndex(), 1);
        QVERIFY(presentation.handleKey(Qt::Key_Left, Qt::NoModifier, QStringLiteral("")));
        QCOMPARE(presentation.slideIndex(), 0);
        QVERIFY(presentation.handleKey(Qt::Key_End, Qt::NoModifier, QStringLiteral("")));
        QCOMPARE(presentation.slideIndex(), 3);
        QVERIFY(presentation.handleKey(Qt::Key_Home, Qt::NoModifier, QStringLiteral("")));
        QCOMPARE(presentation.slideIndex(), 0);
        QCOMPARE(presentation.slideCount(), 4);
    }

    void digitsThenEnterJumpThroughTheKeyHandler() {
        Presentation presentation;
        presentation.setDeck(plainDeck(15));

        QVERIFY(presentation.handleKey(Qt::Key_1, Qt::NoModifier, QStringLiteral("1")));
        QVERIFY(presentation.handleKey(Qt::Key_4, Qt::NoModifier, QStringLiteral("4")));
        QCOMPARE(presentation.jumpBuffer(), QStringLiteral("14"));
        QVERIFY(presentation.handleKey(Qt::Key_Return, Qt::NoModifier, QStringLiteral("")));
        QCOMPARE(presentation.slideIndex(), 13);
        QVERIFY(presentation.jumpBuffer().isEmpty());
    }

    void escapeAbandonsAHalfTypedJump() {
        Presentation presentation;
        presentation.setDeck(plainDeck(15));
        QSignalSpy exits(&presentation, &Presentation::requestExit);

        presentation.handleKey(Qt::Key_1, Qt::NoModifier, QStringLiteral("1"));
        QVERIFY(presentation.handleKey(Qt::Key_Escape, Qt::NoModifier, QStringLiteral("")));
        QVERIFY(presentation.jumpBuffer().isEmpty());
        QCOMPARE(exits.count(), 0);
        QCOMPARE(presentation.slideIndex(), 0);
    }

    void blackAndWhiteToggleTheAudienceScreen() {
        Presentation presentation;
        presentation.setDeck(plainDeck(2));

        QVERIFY(presentation.handleKey(Qt::Key_B, Qt::NoModifier, QStringLiteral("b")));
        QCOMPARE(presentation.blank(), QStringLiteral("black"));
        QVERIFY(presentation.handleKey(Qt::Key_B, Qt::NoModifier, QStringLiteral("b")));
        QVERIFY(presentation.blank().isEmpty());

        presentation.handleKey(Qt::Key_W, Qt::NoModifier, QStringLiteral("w"));
        QCOMPARE(presentation.blank(), QStringLiteral("white"));
        presentation.handleKey(Qt::Key_B, Qt::NoModifier, QStringLiteral("b"));
        QCOMPARE(presentation.blank(), QStringLiteral("black"));
    }

    void escapeClearsWhatIsOpenBeforeItExits() {
        Presentation presentation;
        presentation.setDeck(plainDeck(2));
        QSignalSpy exits(&presentation, &Presentation::requestExit);

        presentation.setBlank(QStringLiteral("black"));
        presentation.handleKey(Qt::Key_Escape, Qt::NoModifier, QStringLiteral(""));
        QVERIFY(presentation.blank().isEmpty());
        QCOMPARE(exits.count(), 0);

        presentation.handleKey(Qt::Key_Escape, Qt::NoModifier, QStringLiteral(""));
        QCOMPARE(exits.count(), 1);
    }

    void aBoundKeyShowsAndHidesItsOverlay() {
        Presentation presentation;
        presentation.setDeck(deck({QString(), QStringLiteral("q")}));

        QVERIFY(presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q")));
        QCOMPARE(presentation.recall(), QStringLiteral("q"));
        QVERIFY(presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q")));
        QVERIFY(presentation.recall().isEmpty());

        // Space and Escape dismiss it too (spec §4.9).
        presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q"));
        presentation.handleKey(Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "));
        QVERIFY(presentation.recall().isEmpty());
        presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q"));
        presentation.handleKey(Qt::Key_Escape, Qt::NoModifier, QStringLiteral(""));
        QVERIFY(presentation.recall().isEmpty());
    }

    void anOverlayLeavesThePositionAlone() {
        Presentation presentation;
        presentation.setDeck(deck({QString(), QString(), QStringLiteral("q")}));
        presentation.gotoSlide(1);

        presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q"));
        presentation.handleKey(Qt::Key_Q, Qt::NoModifier, QStringLiteral("q"));
        QCOMPARE(presentation.slideIndex(), 1);
    }

    void aReservedKeyBeatsADeckBinding() {
        Presentation presentation;
        presentation.setDeck(deck({QString(), QStringLiteral("b")}));

        presentation.handleKey(Qt::Key_B, Qt::NoModifier, QStringLiteral("b"));
        QCOMPARE(presentation.blank(), QStringLiteral("black"));
        QVERIFY(presentation.recall().isEmpty());
    }

    void unhandledKeysAreLeftForTheWindow() {
        Presentation presentation;
        presentation.setDeck(plainDeck(2));

        QVERIFY(!presentation.handleKey(Qt::Key_Z, Qt::NoModifier, QStringLiteral("z")));
        QVERIFY(!presentation.handleKey(Qt::Key_S, Qt::ControlModifier, QStringLiteral("s")));
    }

    void controlQuestionOpensTheShortcutSheet() {
        Presentation presentation;
        presentation.setDeck(plainDeck(2));

        QVERIFY(presentation.handleKey(Qt::Key_Question,
                                       Qt::ControlModifier | Qt::ShiftModifier,
                                       QStringLiteral("?")));
        QVERIFY(presentation.shortcutsVisible());
        // Escape takes the sheet away without ending the talk.
        QSignalSpy exits(&presentation, &Presentation::requestExit);
        presentation.handleKey(Qt::Key_Escape, Qt::NoModifier, QStringLiteral(""));
        QVERIFY(!presentation.shortcutsVisible());
        QCOMPARE(exits.count(), 0);
    }

    void theOverviewGridPicksASlideWithTheArrows() {
        Presentation presentation;
        presentation.setDeck(plainDeck(4));

        QVERIFY(presentation.handleKey(Qt::Key_O, Qt::NoModifier, QStringLiteral("o")));
        QVERIFY(presentation.overview());
        presentation.handleKey(Qt::Key_Right, Qt::NoModifier, QStringLiteral(""));
        presentation.handleKey(Qt::Key_Down, Qt::NoModifier, QStringLiteral(""));
        QCOMPARE(presentation.slideIndex(), 2);

        presentation.handleKey(Qt::Key_Return, Qt::NoModifier, QStringLiteral(""));
        QVERIFY(!presentation.overview());
        QCOMPARE(presentation.slideIndex(), 2);
    }

    void notesOverlayIsForTheSingleScreenCase() {
        Presentation presentation;
        presentation.setDeck(plainDeck(2));

        // Nothing has been started, so no output is assigned and the overlay
        // stays out of the way rather than putting notes on the audience screen.
        QVERIFY(!presentation.singleOutput());
        presentation.handleKey(Qt::Key_N, Qt::NoModifier, QStringLiteral("n"));
        QVERIFY(!presentation.notesOverlay());
    }

    void theShortcutSheetListsEveryKeyOnce() {
        Presentation presentation;
        const QStringList rows = presentation.shortcutReference();

        QVERIFY(rows.size() >= 10);
        QSet<QString> keys;
        for (const QString &row : rows) {
            const QStringList parts = row.split(QLatin1Char('\t'));
            QCOMPARE(parts.size(), 2);
            QVERIFY(!parts.at(0).trimmed().isEmpty());
            QVERIFY(!parts.at(1).trimmed().isEmpty());
            keys.insert(parts.at(0));
        }
        QCOMPARE(keys.size(), rows.size());
    }

    // --- The projector legibility floor (spec §6) -------------------------

    void onlyTheAudienceGetsTheContrastFloor() {
        // Mid grey on near-black: legible a foot from a laptop, not legible on
        // a projector across a room.
        const QJsonObject exact{{QStringLiteral("background"), QStringLiteral("#101010")},
                                {QStringLiteral("foreground"), QStringLiteral("#3a3a3a")},
                                {QStringLiteral("muted"), QStringLiteral("#2b2b2b")},
                                {QStringLiteral("accent"), QStringLiteral("#243056")}};
        QJsonObject deckJson = plainDeck(2);
        deckJson.insert(QStringLiteral("palette"), exact);

        Presentation presentation;
        presentation.setDeck(deckJson);

        // The presenter, the preview and anything else keep the theme exactly
        // as it was chosen.
        QCOMPARE(presentation.deckForRole(QStringLiteral("presenter"))
                     .value(QStringLiteral("palette")).toObject(), exact);
        QCOMPARE(presentation.deckForRole(QStringLiteral("preview"))
                     .value(QStringLiteral("palette")).toObject(), exact);
        QCOMPARE(QJsonObject::fromVariantMap(presentation.palette()), exact);

        // The audience does not.
        const QJsonObject audience = presentation.deckForRole(QStringLiteral("audience"))
                                         .value(QStringLiteral("palette")).toObject();
        QVERIFY(audience != exact);
        QCOMPARE(audience, OmarchyTheme::paletteForRole(exact, QStringLiteral("audience")));
        // The background is what everything is measured against, so it stays.
        QCOMPARE(audience.value(QStringLiteral("background")).toString(),
                 QStringLiteral("#101010"));
        QVERIFY(OmarchyTheme::contrastRatio(
                    audience.value(QStringLiteral("foreground")).toString(),
                    QStringLiteral("#101010")) >= 4.5);
        // ...and the window chrome reads the same floored palette.
        QCOMPARE(QJsonObject::fromVariantMap(presentation.audiencePalette()), audience);

        // Only the palette differs; the slides both windows draw are identical.
        QCOMPARE(presentation.deckForRole(QStringLiteral("audience"))
                     .value(QStringLiteral("slides")).toArray(),
                 presentation.deckForRole(QStringLiteral("presenter"))
                     .value(QStringLiteral("slides")).toArray());
    }

    void aPaletteThatAlreadyClearsTheFloorIsLeftAlone() {
        const QJsonObject exact{{QStringLiteral("background"), QStringLiteral("#101010")},
                                {QStringLiteral("foreground"), QStringLiteral("#ffffff")},
                                {QStringLiteral("muted"), QStringLiteral("#cccccc")},
                                {QStringLiteral("accent"), QStringLiteral("#eeeeee")}};
        QJsonObject deckJson = plainDeck(2);
        deckJson.insert(QStringLiteral("palette"), exact);

        Presentation presentation;
        presentation.setDeck(deckJson);
        QCOMPARE(presentation.deckForRole(QStringLiteral("audience"))
                     .value(QStringLiteral("palette")).toObject(), exact);
    }

    void aDeckWithNoPaletteStillRenders() {
        // A deck opened before the theme has loaded (renderer contract §1).
        Presentation presentation;
        presentation.setDeck(plainDeck(2));

        QVERIFY(presentation.audiencePalette().isEmpty());
        QCOMPARE(presentation.deckForRole(QStringLiteral("audience"))
                     .value(QStringLiteral("slides")).toArray().size(), 2);
    }

    void theTimerResets() {
        Presentation presentation;
        QCOMPARE(presentation.elapsedSeconds(), 0);
        presentation.resetTimer();
        QCOMPARE(presentation.elapsedSeconds(), 0);
    }

    void everyScreenIsAnOutput() {
        Presentation presentation;
        QCOMPARE(presentation.outputs().size(), QGuiApplication::screens().size());
    }

    void presentationViewsRefitAfterAClientResize() {
        // The compositor owns top-level resize on Wayland. The focused seam we
        // can cover without a Hyprland session is the QML wiring: each browser
        // item follows its parent client size, then gives render.js its normal
        // resize event after the Qt Quick layout settles.
        const auto qml = [](const QString &name) {
            const QByteArray relative = (QStringLiteral("../src/") + name).toUtf8();
            QFile file(QFINDTESTDATA(relative.constData()));
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
                return QString();
            return QString::fromUtf8(file.readAll());
        };

        const QString audience = qml(QStringLiteral("AudienceWindow.qml"));
        QVERIFY(!audience.isEmpty());
        QVERIFY(audience.contains(QStringLiteral("width: parent.width")));
        QVERIFY(audience.contains(QStringLiteral("height: parent.height")));
        QVERIFY(audience.contains(QStringLiteral("onWidthChanged: viewportResize.restart()")));
        QVERIFY(audience.contains(QStringLiteral("onHeightChanged: viewportResize.restart()")));

        const QString presenter = qml(QStringLiteral("PresenterWindow.qml"));
        QVERIFY(!presenter.isEmpty());
        QCOMPARE(presenter.count(QStringLiteral("onWidthChanged: viewportResize.restart()")), 2);
        QCOMPARE(presenter.count(QStringLiteral("onHeightChanged: viewportResize.restart()")), 2);

        const QString resizeEvent = QStringLiteral("window.dispatchEvent(new Event('resize'))");
        QVERIFY(audience.contains(resizeEvent));
        QCOMPARE(presenter.count(resizeEvent), 2);
    }

    void audienceWindowHasAnExplicitIndependentTopLevelIdentity() {
        // These fields are read by QQuickWindow before the compositor sees a
        // surface. Keeping them in QML prevents a future component refactor
        // from turning the shareable audience surface into a dialog or child.
        const QByteArray relative = QByteArrayLiteral("../src/AudienceWindow.qml");
        QFile file(QFINDTESTDATA(relative.constData()));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString audience = QString::fromUtf8(file.readAll());

        QVERIFY(audience.contains(QStringLiteral("Window {")));
        QVERIFY(audience.contains(QStringLiteral("visible: false")));
        QVERIFY(audience.contains(QStringLiteral("flags: Qt.Window")));
        QVERIFY(audience.contains(QStringLiteral("modality: Qt.NonModal")));
        QVERIFY(audience.contains(QStringLiteral("transientParent: null")));
        QVERIFY(audience.contains(QStringLiteral("presentation.deckTitle.length > 0")));
        QVERIFY(audience.contains(QStringLiteral("presentation.deckTitle + \" — Omapresent\"")));
        QVERIFY(audience.contains(QStringLiteral(": \"Omapresent\"")));
    }

    void presentationLifecycleKeepsTheAudienceAsATopLevel() {
        // This uses the production lifecycle with a native factory, rather
        // than a WebEngineView. Desktop holds are off so the test cannot alter
        // the running desktop session.
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(2));
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting([&audience](const QString &source) {
            auto *window = new QQuickWindow;
            if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                audience = window;
            return window;
        });
        presentation.start(0);

        QVERIFY(audience);
        QVERIFY(presentation.active());

        QCOMPARE(audience->parent(), nullptr);
        QCOMPARE(audience->transientParent(), nullptr);
        QCOMPARE(audience->modality(), Qt::NonModal);
        QCOMPARE(audience->type(), Qt::Window);
        QVERIFY(audience->flags().testFlag(Qt::Window));
        QVERIFY(audience->isVisible());

        presentation.stop();
        QTRY_VERIFY_WITH_TIMEOUT(audience.isNull(), 5000);
        QVERIFY(!presentation.active());
    }

    // --- Window state (spec §5.1) -----------------------------------------

    void audienceOpensAsAnOrdinaryWindow() {
        // The whole point of T39: Present must not take over the display. A
        // windowed top-level is what the compositor can tile, move and resize,
        // and what a call can share as one window.
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(3));
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting([&audience](const QString &source) {
            auto *window = new QQuickWindow;
            if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                audience = window;
            return window;
        });
        presentation.start(0);

        QVERIFY(audience);
        QCOMPARE(audience->visibility(), QWindow::Windowed);
        QVERIFY(!presentation.audienceFullScreen());
        QVERIFY(audience->isVisible());

        // Windowed, but still its own top-level rather than a dialog.
        QCOMPARE(audience->transientParent(), nullptr);
        QCOMPARE(audience->modality(), Qt::NonModal);
        QVERIFY(audience->flags().testFlag(Qt::Window));

        presentation.stop();
    }

    void fullscreenGoesBothWays() {
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(3));
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting([&audience](const QString &source) {
            auto *window = new QQuickWindow;
            if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                audience = window;
            return window;
        });
        presentation.start(0);
        QVERIFY(audience);

        presentation.toggleFullscreen();
        QCOMPARE(audience->visibility(), QWindow::FullScreen);
        QVERIFY(presentation.audienceFullScreen());

        // And back: a presenter who fullscreens by accident has to be able to
        // undo it with the same key.
        presentation.toggleFullscreen();
        QCOMPARE(audience->visibility(), QWindow::Windowed);
        QVERIFY(!presentation.audienceFullScreen());

        presentation.stop();
    }

    void f11IsTheSameKeyAsF() {
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(3));
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting([&audience](const QString &source) {
            auto *window = new QQuickWindow;
            if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                audience = window;
            return window;
        });
        presentation.start(0);
        QVERIFY(audience);

        QVERIFY(presentation.handleKey(Qt::Key_F11, Qt::NoModifier, QString()));
        QCOMPARE(audience->visibility(), QWindow::FullScreen);
        QVERIFY(presentation.handleKey(Qt::Key_F11, Qt::NoModifier, QString()));
        QCOMPARE(audience->visibility(), QWindow::Windowed);

        // F is the documented key and must still do exactly this.
        QVERIFY(presentation.handleKey(Qt::Key_F, Qt::NoModifier, QString()));
        QCOMPARE(audience->visibility(), QWindow::FullScreen);
        QVERIFY(presentation.handleKey(Qt::Key_F, Qt::NoModifier, QString()));
        QCOMPARE(audience->visibility(), QWindow::Windowed);

        presentation.stop();
    }

    void aMonitorChangeKeepsTheStateThePresenterChose() {
        // Reassignment re-places the windows. A projector plugged in mid-talk
        // must not undo the presenter's F11, and must not fullscreen a window
        // they deliberately left windowed.
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(3));
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting([&audience](const QString &source) {
            auto *window = new QQuickWindow;
            if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                audience = window;
            return window;
        });
        presentation.start(0);
        QVERIFY(audience);

        // assignMonitors ends by emitting positionChanged, so the spy is how
        // this test knows the reassignment really happened and is not passing
        // because nothing moved.
        QSignalSpy reassigned(&presentation, &Presentation::positionChanged);

        // Windowed survives a reassignment.
        QVERIFY(reassignOutputs());
        QVERIFY(reassigned.count() > 0);
        QCOMPARE(audience->visibility(), QWindow::Windowed);
        QVERIFY(!presentation.audienceFullScreen());

        // So does fullscreen.
        presentation.toggleFullscreen();
        QCOMPARE(audience->visibility(), QWindow::FullScreen);
        reassigned.clear();
        QVERIFY(reassignOutputs());
        QVERIFY(reassigned.count() > 0);
        QCOMPARE(audience->visibility(), QWindow::FullScreen);
        QVERIFY(presentation.audienceFullScreen());

        presentation.stop();
    }

    void everyPresentationStartsWindowed() {
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(3));
        presentation.setWindowFactoryForTesting(
            [](const QString &) { return new QQuickWindow; });

        presentation.start(0);
        presentation.toggleFullscreen();
        QVERIFY(presentation.audienceFullScreen());
        presentation.stop();

        // The next talk is a fresh window, not the last one's leftovers.
        presentation.start(0);
        QVERIFY(!presentation.audienceFullScreen());
        presentation.stop();
    }

    void theAudienceIsWindowedOnWhicheverOutputItLandsOn() {
        // Which output the audience takes is assignOutputs' decision and is
        // covered by the cases above; a second screen cannot be synthesised on
        // the offscreen platform. What is asserted here is the part that does
        // not depend on the screen count: the state it is placed in.
        if (QGuiApplication::screens().isEmpty())
            QSKIP("No screen is available for a presentation window.");

        const MonitorAssignment twoOutputs =
            assignOutputs({output("eDP-1", true), output("HDMI-A-1")});
        QCOMPARE(twoOutputs.audience, 1);
        QVERIFY(!twoOutputs.sharedOutput());

        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(2));
        QStringList sources;
        QPointer<QQuickWindow> audience;
        presentation.setWindowFactoryForTesting(
            [&sources, &audience](const QString &source) {
                sources.append(source);
                auto *window = new QQuickWindow;
                if (source == QStringLiteral("qrc:/AudienceWindow.qml"))
                    audience = window;
                return window;
            });
        presentation.start(0);

        QVERIFY(sources.contains(QStringLiteral("qrc:/AudienceWindow.qml")));
        QVERIFY(audience);
        QCOMPARE(audience->visibility(), QWindow::Windowed);
        QCOMPARE(audience->screen(), QGuiApplication::screens().value(0));

        presentation.stop();
    }

    void bothFullscreenKeysAreInTheReference() {
        Presentation presentation;
        const QStringList reference = presentation.shortcutReference();
        const auto fullscreenRow = std::find_if(
            reference.cbegin(), reference.cend(), [](const QString &row) {
                return row.contains(QStringLiteral("Fullscreen"));
            });
        QVERIFY(fullscreenRow != reference.cend());
        QVERIFY(fullscreenRow->startsWith(QStringLiteral("F / F11\t")));
    }

    void thePresenterCarriesTheFullscreenControl() {
        // PresenterWindow.qml pulls in QtWebEngine, which cannot be
        // instantiated in this binary, so the declaration is asserted the same
        // way the other window-identity cases assert theirs.
        const QString presenter = presenterWindowSource();
        QVERIFY(!presenter.isEmpty());

        QVERIFY(presenter.contains(QStringLiteral("objectName: \"audienceFullScreenToggle\"")));
        QVERIFY(presenter.contains(QStringLiteral("presentation.toggleFullscreen()")));
        // It names the state it moves to, so it is readable at a glance.
        QVERIFY(presenter.contains(
            QStringLiteral("presentation.audienceFullScreen ? \"Windowed\" : \"Fullscreen\"")));
    }

    void theFullscreenControlIsUsableWithoutAMouse() {
        const QString presenter = presenterWindowSource();
        QVERIFY(!presenter.isEmpty());

        // A button, and one that says what it is, for anything reading the
        // window through the accessibility bridge rather than looking at it.
        QVERIFY(presenter.contains(QStringLiteral("Accessible.role: Accessible.Button")));
        QVERIFY(presenter.contains(QStringLiteral("Accessible.name: fullScreenLabel.text")));
        QVERIFY(presenter.contains(QStringLiteral("Accessible.description:")));
        QVERIFY(presenter.contains(
            QStringLiteral("Accessible.onPressAction: fullScreenToggle.activate()")));

        // Reachable by Tab, activated by Return, Enter or Space.
        QVERIFY(presenter.contains(QStringLiteral("activeFocusOnTab: true")));
        QVERIFY(presenter.contains(QStringLiteral("event.key === Qt.Key_Return")));
        QVERIFY(presenter.contains(QStringLiteral("event.key === Qt.Key_Enter")));
        QVERIFY(presenter.contains(QStringLiteral("event.key === Qt.Key_Space")));

        // Focus is visible, and the mouse still works exactly as it did.
        QVERIFY(presenter.contains(
            QStringLiteral("border.width: fullScreenToggle.activeFocus ? 2 : 1")));
        QVERIFY(presenter.contains(QStringLiteral("fullScreenArea.containsMouse")));
        QVERIFY(presenter.contains(QStringLiteral("cursorShape: Qt.PointingHandCursor")));

        // Focusing the control must not strand the presenter: anything that is
        // not an activation key still drives the talk.
        QVERIFY(presenter.contains(QStringLiteral(
            "event.accepted = presentation.handleKey(event.key, event.modifiers,")));
    }

    void tabReachesTheChromeWhenTheSlideHasNoPlayers() {
        // Spec §4.8 gives Tab to the players on the slide. With none there is
        // nothing to cycle, and claiming the key would leave the presenter's
        // own controls unreachable from the keyboard.
        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(2));

        QVERIFY(!presentation.handleKey(Qt::Key_Tab, Qt::NoModifier, QString()));

        // A slide that does have players keeps Tab.
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"mediaCount\":2}"));
        QVERIFY(presentation.handleKey(Qt::Key_Tab, Qt::NoModifier, QString()));

        // And gives it back when the talk moves to a slide without them.
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":1,\"slideCount\":2,\"mediaCount\":0}"));
        QVERIFY(!presentation.handleKey(Qt::Key_Tab, Qt::NoModifier, QString()));
    }

    void aScrollInTheAudienceWindowSurvivesTheNextBullet() {
        // The audience page scrolls natively under the pointer. With the
        // presenter as master that scroll never became the talk's position, so
        // the next reveal sent the audience back to the top of the slide.
        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(2));
        const QString audience = QStringLiteral("audience");
        const QString presenter = QStringLiteral("presenter");
        presentation.viewReady(audience);
        presentation.viewReady(presenter);
        presentation.presenterHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":5,"
            "\"scrollFraction\":0}"));
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":5,"
            "\"scrollFraction\":0}"));

        QSignalSpy scripts(&presentation, &Presentation::runInView);
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":5,"
            "\"scrollFraction\":0.5,\"userScroll\":true}"));

        // The presenter follows the audience to the same place.
        bool presenterFollowed = false;
        for (const QList<QVariant> &emission : scripts) {
            presenterFollowed = presenterFollowed
                || (emission.at(0).toString() == presenter
                    && emission.at(1).toString().contains(QStringLiteral("setScroll(0.5")));
        }
        QVERIFY(presenterFollowed);

        scripts.clear();
        presentation.next();
        for (const QList<QVariant> &emission : scripts) {
            if (emission.at(0).toString() == audience)
                QVERIFY2(!emission.at(1).toString().contains(QStringLiteral("setScroll")),
                         qPrintable(emission.at(1).toString()));
        }

        // A follower settling a pixel away from where it was sent is an echo,
        // not a scroll, and must not start the two windows chasing each other.
        scripts.clear();
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":1,\"fragmentCount\":5,"
            "\"scrollFraction\":0.5004,\"userScroll\":true}"));
        for (const QList<QVariant> &emission : scripts)
            QVERIFY2(!emission.at(1).toString().contains(QStringLiteral("setScroll")),
                     qPrintable(emission.at(1).toString()));
    }

    void scrollingTheNotesIsNotUndoneByAnAudienceThatCannotScroll() {
        // The presenter page carries the speaker notes under the slide, so it
        // can be taller than the audience page. A slide that fits the audience
        // screen then scrolls only in the presenter window. The audience is
        // sent the same fraction, cannot move, and reports 0. That report was
        // taken for a scroll and sent the presenter back to the top, so the
        // rest of the notes could never be read.
        Presentation presentation;
        presentation.setEnvironmentPreferences(false, false);
        presentation.setDeck(plainDeck(2));
        const QString audience = QStringLiteral("audience");
        const QString presenter = QStringLiteral("presenter");
        presentation.viewReady(audience);
        presentation.viewReady(presenter);
        const QString top = QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":0,"
            "\"scrollFraction\":0,\"scrollable\":%1}");
        presentation.presenterHost()->state(top.arg(QStringLiteral("true")));
        presentation.audienceHost()->state(top.arg(QStringLiteral("false")));

        QSignalSpy scripts(&presentation, &Presentation::runInView);
        // Down arrow in the presenter window: its page scrolls and says so.
        presentation.presenterHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":0,"
            "\"scrollFraction\":0.6,\"scrollable\":true,\"userScroll\":false}"));
        // The audience was sent there, could not go, and answers from the top.
        presentation.audienceHost()->state(QStringLiteral(
            "{\"slideIndex\":0,\"slideCount\":2,\"fragment\":0,\"fragmentCount\":0,"
            "\"scrollFraction\":0,\"scrollable\":false,\"userScroll\":false}"));

        for (const QList<QVariant> &emission : scripts) {
            if (emission.at(0).toString() == presenter)
                QVERIFY2(!emission.at(1).toString().contains(QStringLiteral("setScroll")),
                         qPrintable(emission.at(1).toString()));
        }
    }

    void theStartCommentDescribesWhatStartDoes() {
        // src/presentation.h is what another agent reads before calling start().
        // It said the audience goes fullscreen, which stopped being true.
        const QByteArray relative = QByteArrayLiteral("../src/presentation.h");
        QFile file(QFINDTESTDATA(relative.constData()));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString header = QString::fromUtf8(file.readAll());

        QVERIFY(header.contains(QStringLiteral("Both open windowed")));
        QVERIFY(!header.contains(
            QStringLiteral("the audience goes fullscreen on the external/non-primary one")));
    }

    void thePresentKeyListNamesBothFullscreenKeys() {
        // The Ctrl+? sheet in the editor is the other place a user reads these.
        const QByteArray relative = QByteArrayLiteral("../src/Main.qml");
        QFile file(QFINDTESTDATA(relative.constData()));
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString editor = QString::fromUtf8(file.readAll());

        QVERIFY(editor.contains(QStringLiteral("F / F11  Fullscreen the audience window")));
    }

    void presenterAndEditorRemainSeparateWindowDeclarations() {
        const auto qml = [](const QString &name) {
            const QByteArray relative = (QStringLiteral("../src/") + name).toUtf8();
            QFile file(QFINDTESTDATA(relative.constData()));
            if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
                return QString();
            return QString::fromUtf8(file.readAll());
        };

        const QString presenter = qml(QStringLiteral("PresenterWindow.qml"));
        QVERIFY(!presenter.isEmpty());
        QVERIFY(presenter.contains(QStringLiteral("Window {")));
        QVERIFY(presenter.contains(QStringLiteral("title: \"Presenter - Omapresent\"")));

        const QString editor = qml(QStringLiteral("Main.qml"));
        QVERIFY(!editor.isEmpty());
        QVERIFY(editor.contains(QStringLiteral("ApplicationWindow {")));
        QVERIFY(editor.contains(QStringLiteral("backend.deckTitle + \" - Omapresent\"")));
    }
};

OMAPRESENT_TEST_SUITE(PresentationTest)
#include "tst_presentation.moc"
