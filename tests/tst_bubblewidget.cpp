#include <QtTest>

#include "bubblewidget.h"

class BubbleWidgetTest : public QObject
{
    Q_OBJECT

private slots:
    void hidesAfterTextIsFullyDisplayed()
    {
        BubbleWidget bubble;
        bubble.setAttribute(Qt::WA_DontShowOnScreen);
        bubble.setDisplayDurationSeconds(1);
        QSignalSpy hidden(&bubble, &BubbleWidget::bubbleHidden);

        bubble.showMessage(QStringLiteral("a"));
        QCOMPARE(hidden.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(hidden.count(), 1, 2000);
    }

    void newMessageRestartsFadeTimer()
    {
        BubbleWidget bubble;
        bubble.setAttribute(Qt::WA_DontShowOnScreen);
        bubble.setDisplayDurationSeconds(1);
        QSignalSpy hidden(&bubble, &BubbleWidget::bubbleHidden);

        bubble.showMessage(QStringLiteral("a"));
        QTest::qWait(400);
        bubble.showMessage(QStringLiteral("b"));
        QTest::qWait(800);
        QCOMPARE(hidden.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(hidden.count(), 1, 1200);
    }
};

QTEST_MAIN(BubbleWidgetTest)
#include "tst_bubblewidget.moc"
