#include "bubblewidget.h"
#include "ui_bubblewidget.h"

#include <QPainter>
#include <QPainterPath>
#include <QEvent>
BubbleWidget::BubbleWidget(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::BubbleWidget)
    , m_timer(nullptr)
    , m_hideTimer(nullptr)
    , m_idex(0)
    , m_displayDurationSeconds(15)
{
    ui->setupUi(this);

    setWindowFlags(Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);

    hide();

    m_timer = new QTimer(this);
    connect(m_timer,&QTimer::timeout,this,&BubbleWidget::typeWriteEffect);

    m_hideTimer = new QTimer(this);
    m_hideTimer->setSingleShot(true);
    connect(m_hideTimer, &QTimer::timeout, this, [this]() {
        hide();
        emit bubbleHidden();
    });
}

BubbleWidget::~BubbleWidget()
{
    delete ui;
}

void BubbleWidget::showMessage(const QString& text)
{
    m_hideTimer->stop();
    m_text=text;
    m_idex=0;
    ui->label_text->clear();

    setFixedSize(250,120);    
    emit bubbleShown();
    this->show();
    m_timer->start(50);


}

void BubbleWidget::setDisplayDurationSeconds(int seconds)
{
    m_displayDurationSeconds = qBound(1, seconds, 3600);
    if (isVisible() && !m_timer->isActive())
        m_hideTimer->start(m_displayDurationSeconds * 1000);
}



void BubbleWidget::paintEvent(QPaintEvent *event)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);//抗锯齿
    //paint the label_text
    QPainterPath path;
    path.addRoundedRect(rect(),15,15);
    painter.fillPath(path,QColor(0,0,0,180));
}



void BubbleWidget::typeWriteEffect()
{
    if(m_idex<m_text.length()){
        m_idex++;
        ui->label_text->setText(m_text.left(m_idex));
    }
    else{
        m_timer->stop();
        m_hideTimer->start(m_displayDurationSeconds * 1000);
    }
}

