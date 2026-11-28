#include "lcd_init.h"
#include "delay.h"

void LCD_GPIO_Init(void)
{
	GPIO_InitTypeDef  GPIO_InitStructure;
 	RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOA, ENABLE);	 //使能A端口时钟
	GPIO_InitStructure.GPIO_Pin = GPIO_Pin_0|GPIO_Pin_1|GPIO_Pin_2|GPIO_Pin_3|GPIO_Pin_4|GPIO_Pin_5;	 
 	GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_PP; 		 //推挽输出
	GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;//速度50MHz
 	GPIO_Init(GPIOA, &GPIO_InitStructure);	  //初始化GPIOA
 	GPIO_SetBits(GPIOA,GPIO_Pin_0|GPIO_Pin_1|GPIO_Pin_2|GPIO_Pin_3|GPIO_Pin_4|GPIO_Pin_5);
}


/******************************************************************************
      函数说明：LCD串行数据写入函数
      入口数据：dat  要写入的串行数据
      返回值：  无
******************************************************************************/
void LCD_Writ_Bus(u8 dat) 
{	
	u8 i;
	LCD_CS_Clr();
	for(i=0;i<8;i++)
	{			  
		LCD_SCLK_Clr();
		if(dat&0x80)
		{
		   LCD_MOSI_Set();
		}
		else
		{
		   LCD_MOSI_Clr();
		}
		LCD_SCLK_Set();
		dat<<=1;
	}	
  LCD_CS_Set();	
}


/******************************************************************************
      函数说明：LCD写入数据
      入口数据：dat 写入的数据
      返回值：  无
******************************************************************************/
void LCD_WR_DATA8(u8 dat)
{
	LCD_Writ_Bus(dat);
}


/******************************************************************************
      函数说明：LCD写入数据
      入口数据：dat 写入的数据
      返回值：  无
******************************************************************************/
void LCD_WR_DATA(u16 dat)
{
	LCD_Writ_Bus(dat>>8);
	LCD_Writ_Bus(dat);
}


/******************************************************************************
      函数说明：LCD写入命令
      入口数据：dat 写入的命令
      返回值：  无
******************************************************************************/
void LCD_WR_REG(u8 dat)
{
	LCD_DC_Clr();//写命令
	LCD_Writ_Bus(dat);
	LCD_DC_Set();//写数据
}


/******************************************************************************
      函数说明：设置起始和结束地址
      入口数据：x1,x2 设置列的起始和结束地址
                y1,y2 设置行的起始和结束地址
      返回值：  无
******************************************************************************/
void LCD_Address_Set(u16 x1,u16 y1,u16 x2,u16 y2)
{
		LCD_WR_REG(0x2a);//列地址设置
		LCD_WR_DATA(x1);
		LCD_WR_DATA(x2);
		LCD_WR_REG(0x2b);//行地址设置
		LCD_WR_DATA(y1);
		LCD_WR_DATA(y2);
		LCD_WR_REG(0x2c);//储存器写
}

void LCD_Init(void)
{
	LCD_GPIO_Init();//初始化GPIO
	
	LCD_RES_Clr();//复位
	delay_ms(100);
	LCD_RES_Set();
	delay_ms(100);
	
	LCD_BLK_Set();//打开背光
 		//---------Start Initial Code ------//
	LCD_WR_REG(0xff);
	LCD_WR_DATA(0xa5);
	LCD_WR_REG(0xE7); //TE_output_en
	LCD_WR_DATA(0x10);
	LCD_WR_REG(0x35); //TE_ interface_en
	LCD_WR_DATA(0x00);//01
	LCD_WR_REG(0X36);// Memory Access Control
	if(USE_HORIZONTAL==0)LCD_WR_DATA(0xC0);
	else if(USE_HORIZONTAL==1)LCD_WR_DATA(0x00);
	else if(USE_HORIZONTAL==2)LCD_WR_DATA(0xA0);
	else LCD_WR_DATA(0x70);
	LCD_WR_REG(0x3A);
	LCD_WR_DATA(0x01);//01---565/00---666
	LCD_WR_REG(0x40);
	LCD_WR_DATA(0x01);//01:IPS/00:TN
	LCD_WR_REG(0x41);
	LCD_WR_DATA(0x03);//01--8bit//03--16bit
	LCD_WR_REG(0x44); //VBP
	LCD_WR_DATA(0x15); 
	LCD_WR_REG(0x45); //VFP
	LCD_WR_DATA(0x15);
	LCD_WR_REG(0x7d);//vdds_trim[2:0]
	LCD_WR_DATA(0x03);

	LCD_WR_REG(0xc1);//avdd_clp_en avdd_clp[1:0] avcl_clp_en avcl_clp[1:0]
	LCD_WR_DATA(0xbb);//0xbb 88 a2
	LCD_WR_REG(0xc2);//vgl_clp_en vgl_clp[2:0]
	LCD_WR_DATA(0x05);
	LCD_WR_REG(0xc3);//vgl_clp_en vgl_clp[2:0]
	LCD_WR_DATA(0x10);
	LCD_WR_REG(0xc6);//avdd_ratio_sel avcl_ratio_sel vgh_ratio_sel[1:0] vgl_ratio_sel[1:0]
	LCD_WR_DATA(0x3e);
	LCD_WR_REG(0xc7);//mv_clk_sel[1:0] avdd_clk_sel[1:0] avcl_clk_sel[1:0]
	LCD_WR_DATA(0x25);
	LCD_WR_REG(0xc8);// VGL_CLK_sel
	LCD_WR_DATA(0x21);
	LCD_WR_REG(0x7a);// user_vgsp
	LCD_WR_DATA(0x51); //58
	LCD_WR_REG(0x6f);// user_gvdd
	LCD_WR_DATA(0x49); //4F
	LCD_WR_REG(0x78);// user_gvcl
	LCD_WR_DATA(0x57); //70
	LCD_WR_REG(0xc9);
	LCD_WR_DATA(0x00);
	LCD_WR_REG(0x67);
	LCD_WR_DATA(0x11);
	//gate_ed
	LCD_WR_REG(0x51);//gate_st_o[7:0]
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0x52);//gate_ed_o[7:0]
	LCD_WR_DATA(0x7D); //7A
	LCD_WR_REG(0x53);//gate_st_e[7:0]
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0x54);//gate_ed_e[7:0]
	LCD_WR_DATA(0x7D); //7A
	//sorce
	LCD_WR_REG(0x46);//fsm_hbp_o[5:0]
	LCD_WR_DATA(0x0a); 
	LCD_WR_REG(0x47);//fsm_hfp_o[5:0]
	LCD_WR_DATA(0x2a);
	LCD_WR_REG(0x48);//fsm_hbp_e[5:0]
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0x49);//fsm_hfp_e[5:0]
	LCD_WR_DATA(0x1a);
	LCD_WR_REG(0x44); //VBP
	LCD_WR_DATA(0x15);
	LCD_WR_REG(0x45); //VFP
	LCD_WR_DATA(0x15);
	LCD_WR_REG(0x73);
	LCD_WR_DATA(0x08);
	LCD_WR_REG(0x74);
	LCD_WR_DATA(0x10); //0A
	LCD_WR_REG(0x56);//src_ld_wd[1:0] src_ld_st[5:0]
	LCD_WR_DATA(0x43);
	LCD_WR_REG(0x57);//pn_cs_en src_cs_st[5:0]
	LCD_WR_DATA(0x42);
	LCD_WR_REG(0x58);//src_cs_p_wd[6:0]
	LCD_WR_DATA(0x3c);
	LCD_WR_REG(0x59);//src_cs_n_wd[6:0]
	LCD_WR_DATA(0x64);
	LCD_WR_REG(0x5a);//src_pchg_st_o[6:0]
	LCD_WR_DATA(0x41);
	LCD_WR_REG(0x5b);//src_pchg_wd_o[6:0]
	LCD_WR_DATA(0x3C);
	LCD_WR_REG(0x5c);//src_pchg_st_e[6:0]
	LCD_WR_DATA(0x02);
	LCD_WR_REG(0x5d);//src_pchg_wd_e[6:0]
	LCD_WR_DATA(0x3c);
	LCD_WR_REG(0x5e);//src_pol_sw[7:0]
	LCD_WR_DATA(0x1f);
	LCD_WR_REG(0x60);//src_op_st_o[7:0]
	LCD_WR_DATA(0x80); 
	LCD_WR_REG(0x61);//src_op_st_e[7:0]
	LCD_WR_DATA(0x3f);
	LCD_WR_REG(0x62);//src_op_ed_o[9:8] src_op_ed_e[9:8]
	LCD_WR_DATA(0x21);
	LCD_WR_REG(0x63);//src_op_ed_o[7:0]
	LCD_WR_DATA(0x07);
	LCD_WR_REG(0x64);//src_op_ed_e[7:0]
	LCD_WR_DATA(0xe0);
	LCD_WR_REG(0x65);//chopper
	LCD_WR_DATA(0x02);
	LCD_WR_REG(0xca); //avdd_mux_st_o[7:0]
	LCD_WR_DATA(0x20);
	LCD_WR_REG(0xcb); //avdd_mux_ed_o[7:0]
	LCD_WR_DATA(0x52);
	LCD_WR_REG(0xcc); //avdd_mux_st_e[7:0]
	LCD_WR_DATA(0x10);
	LCD_WR_REG(0xcD); //avdd_mux_ed_e[7:0]
	LCD_WR_DATA(0x42);
	LCD_WR_REG(0xD0); //avcl_mux_st_o[7:0]
	LCD_WR_DATA(0x20);
	LCD_WR_REG(0xD1); //avcl_mux_ed_o[7:0]
	LCD_WR_DATA(0x52);
	LCD_WR_REG(0xD2); //avcl_mux_st_e[7:0]
	LCD_WR_DATA(0x10);
	LCD_WR_REG(0xD3); //avcl_mux_ed_e[7:0]
	LCD_WR_DATA(0x42);
	LCD_WR_REG(0xD4); //vgh_mux_st[7:0]
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0xD5); //vgh_mux_ed[7:0]
	LCD_WR_DATA(0x32);
	//gammma boe4.3
	LCD_WR_REG(0x80); //gam_vrp0
	LCD_WR_DATA(0x00);
	LCD_WR_REG(0xA0); //gam_VRN0
	LCD_WR_DATA(0x00);
	LCD_WR_REG(0x81); //gam_vrp1
	LCD_WR_DATA(0x06);//07
	LCD_WR_REG(0xA1); //gam_VRN1
	LCD_WR_DATA(0x08);//06 
	LCD_WR_REG(0x82); //gam_vrp2
	LCD_WR_DATA(0x03);//02
	LCD_WR_REG(0xA2); //gam_VRN2
	LCD_WR_DATA(0x03);//01
	LCD_WR_REG(0x86); //gam_prp0
	LCD_WR_DATA(0x14); //11
	LCD_WR_REG(0xA6); //gam_PRN0
	LCD_WR_DATA(0x14); //10
	LCD_WR_REG(0x87); //gam_prp1
	LCD_WR_DATA(0x2C); //27
	LCD_WR_REG(0xA7); //gam_PRN1
	LCD_WR_DATA(0x26); //27
	LCD_WR_REG(0x83); //gam_vrp3
	LCD_WR_DATA(0x37);
	LCD_WR_REG(0xA3); //gam_VRN3
	LCD_WR_DATA(0x37);
	LCD_WR_REG(0x84); //gam_vrp4
	LCD_WR_DATA(0x35);
	LCD_WR_REG(0xA4); //gam_VRN4
	LCD_WR_DATA(0x35);
	LCD_WR_REG(0x85); //gam_vrp5
	LCD_WR_DATA(0x3f);
	LCD_WR_REG(0xA5); //gam_VRN5
	LCD_WR_DATA(0x3f);
	LCD_WR_REG(0x88); //gam_pkp0
	LCD_WR_DATA(0x0A); //0b
	LCD_WR_REG(0xA8); //gam_PKN0
	LCD_WR_DATA(0x0A); //0b
	LCD_WR_REG(0x89); //gam_pkp1
	LCD_WR_DATA(0x13); //14
	LCD_WR_REG(0xA9); //gam_PKN1
	LCD_WR_DATA(0x12); //13
	LCD_WR_REG(0x8a); //gam_pkp2
	LCD_WR_DATA(0x18); //1a
	LCD_WR_REG(0xAa); //gam_PKN2
	LCD_WR_DATA(0x19); //1a
	LCD_WR_REG(0x8b); //gam_PKP3
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0xAb); //gam_PKN3
	LCD_WR_DATA(0x0a);
	LCD_WR_REG(0x8c); //gam_PKP4
	LCD_WR_DATA(0x17);//14
	LCD_WR_REG(0xAc); //gam_PKN4
	LCD_WR_DATA(0x0B);//08
	LCD_WR_REG(0x8d); //gam_PKP5
	LCD_WR_DATA(0x1A);//17
	LCD_WR_REG(0xAd); //gam_PKN5
	LCD_WR_DATA(0x09);//07
	LCD_WR_REG(0x8e); //gam_PKP6
	LCD_WR_DATA(0x1A); //16 //16
	LCD_WR_REG(0xAe); //gam_PKN6
	LCD_WR_DATA(0x08); //06 //13
	LCD_WR_REG(0x8f); //gam_PKP7
	LCD_WR_DATA(0x1F); //1B
	LCD_WR_REG(0xAf); //gam_PKN7
	LCD_WR_DATA(0x00); //07
	LCD_WR_REG(0x90); //gam_PKP8
	LCD_WR_DATA(0x08);//04
	LCD_WR_REG(0xB0); //gam_PKN8
	LCD_WR_DATA(0x00);//04
	LCD_WR_REG(0x91); //gam_PKP9
	LCD_WR_DATA(0x10);//0A
	LCD_WR_REG(0xB1); //gam_PKN9
	LCD_WR_DATA(0x06);//0A

	LCD_WR_REG(0x92); //gam_PKP10
	LCD_WR_DATA(0x19);//16
	LCD_WR_REG(0xB2); //gam_PKN10
	LCD_WR_DATA(0x15);//15
	LCD_WR_REG(0xff);
	LCD_WR_DATA(0x00);
	LCD_WR_REG(0x11);
	delay_ms(120);

	LCD_WR_REG(0x29);
	delay_ms(20);
} 







