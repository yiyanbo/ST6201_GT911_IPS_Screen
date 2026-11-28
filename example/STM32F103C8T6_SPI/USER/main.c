//////////////////////////////////////////////////////////////////////////////////	 
//本程序只供学习使用，未经作者许可，不得用于其它任何用途
//中景园电子
//店铺地址：http://shop73023976.taobao.com
//
//  文 件 名   : main.c
//  版 本 号   : v2.0
//  作    者   : HuangKai
//  生成日期   : 2018-10-31
//  最近修改   : 
//  功能描述   :演示例程(STM32F103系列)
//              说明: 
//              ----------------------------------------------------------------
//              GND   电源地
//              VCC   3.3v电源
//              SCL   PA0（SCLK）
//              SDA   PA1（MOSI）
//              RES   PA2
//              DC    PA3
//              CS    PA4
//              BLK   PA5
//              ----------------------------------------------------------------
// 修改历史   :
// 日    期   : 
// 作    者   : HuangKai
// 修改内容   : 创建文件
//版权所有，盗版必究。
//Copyright(C) 中景园电子2018-10-31
//All rights reserved
//******************************************************************************/
#include "delay.h"
#include "sys.h"
#include "led.h"
#include "lcd_init.h"
#include "lcd.h"
#include "pic.h"
int main(void)
{
	delay_init();
	LED_Init();//LED初始化
	LCD_Init();//LCD初始化
	LCD_Fill(0,0,LCD_W,LCD_H,WHITE);
	
	while(1)
	{
		LCD_Fill(0,0,80,200,RED);
		LCD_Fill(80,0,160,200,GREEN);
		LCD_Fill(160,0,240,200,BLUE);
		LCD_Fill(240,0,320,200,YELLOW);
		LCD_Fill(320,0,400,200,WHITE);
		LCD_Fill(400,0,480,200,BLACK);
		LCD_ShowString(64,200,"zhengzhouzhongjingyuan",RED,WHITE,32,0);
		LCD_ShowFloatNum1(0,240,4.30,3,RED,WHITE,16);
		LCD_ShowString(64,240,"Inch",RED,WHITE,32,0);
		LCD_ShowChinese(160,240,"中景园电子",RED,WHITE,32,0);		
		LCD_ShowIntNum(350,240,20230916,8,RED,WHITE,32);
	LCD_Fill(0,0,LCD_W,LCD_H,WHITE);
		
		LCD_Fill(0,0,LCD_W,LCD_H,RED);
	LCD_Fill(0,0,LCD_W,LCD_H,GREEN);
	LCD_Fill(0,0,LCD_W,LCD_H,BLUE);
	LCD_Fill(0,0,LCD_W,LCD_H,WHITE);
		

	}
}

