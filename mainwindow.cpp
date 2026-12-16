#include "mainwindow.h"
#include "ui_mainwindow.h"

/* 创建最小化主窗口，当前阶段不初始化任何业务页面或工作线程。 */
MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
{
    ui->setupUi(this);
}

/* 释放 Qt Designer 创建的界面对象。 */
MainWindow::~MainWindow()
{
    delete ui;
}
