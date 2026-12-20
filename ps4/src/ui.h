#ifndef UI_H
#define UI_H

// 初始化 VideoOut 帧缓冲并编码二维码。失败返回 false。
bool ui_init(void);

// 主绘制循环（不返回）：持续把二维码画面提交到屏幕。
void ui_loop(void);

// 诊断 JSON：字体文件可达性、各 face、手柄、协议标记状态。
const char *ui_diag_json(void);

#endif // UI_H
