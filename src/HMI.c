/*
 * HMI.c
 *
 *  Created on: Jul 1, 2026
 *      Author: Nishant Bhange
 */
#include"HMI.h"
#include"EEPROM.h"
#include<stdbool.h>
#include<ADC.h>
#include<string.h>
#include"GPIO.h"
#include"Event_Queue.h"
 volatile HMI_t HMI;
 volatile uint32_t Global_Tick_Count =0 ;
  static volatile uint32_t Systick_Tick_Count=0;


//It gates both the 5-second condenser-before-compressor stagger (COMPRESSOR_STAGGER_DELAY_MS)
//and the 10-second solenoid post-start hold (TICK_COUNT_10SEC) off the same counter
  static volatile uint32_t Systick_Tick_Count_Stagger=0;


// static uint32_t Systick_Tick_Count_User_State=0;
 static uint8_t Prev_Mode=(Mode_t)0xFF;
 static uint8_t Prev_Set_Temp=0xFF;
 static ErrorCode_t Prev_Display_Error_Code = 0xFF;
 static int8_t Prev_Curr_Temp=0x7F;
 EEPROM_Data_t First_EEPROM_Data;

 static Compressor_t Prev_Compressor_State;
 int comp_ct_val=0;
 volatile bool Check_Status_Flag =RESET;
 static bool Heater_First_Boot =RESET;
 static bool OC_Compressor_Tripped =RESET;
 volatile bool Manual_Mode_Flag=RESET;
 volatile uint32_t Manual_Mode_Count=0;
 volatile uint32_t Compressor_Overcurrent_Time_ms=0;
 static void Error_Display_Handler(void);
 static volatile  uint32_t Systick_Tick_Count_ADC_Error =0;

 static bool Forced_Flag=SET;

 static volatile bool     Preset_Combo_Active     = false;
 static volatile uint32_t Preset_Combo_Start_Tick  = 0U;
 static volatile bool     Preset_Combo_Fired       = false;

 volatile UI_State_t UI_State=UI_Normal;

 static uint8_t  Preset_Edit_Param = 0U;
 static uint32_t Preset_Edit_Last_Activity_Tick = 0U;
 /* Compressor key is also "OK" while editing OC presets - armed only
  * after the key is seen released, same reasoning as the current-view
  * close-on-fresh-press below (avoids the entry combo's release firing
  * an immediate false OK). */
 static volatile bool PresetEdit_CompKey_Was_Released = false;
 static float    Edit_Max_Current;
 static uint32_t Edit_Wait_Time_Ms;

 static const char* Preset_Param_Name[OC_PRESET_PARAM_COUNT] = { "RATED CURRENT", "WAIT TIME    " };

 static volatile bool Compressor_Min_On_Time_Flag=RESET ;
 static volatile uint32_t Compressor_Min_On_Time_Tick_Count ;

 static void Enter_Preset_Edit_Mode(void);
 static void Handle_Preset_Edit_Event(HMI_Event_t CurrEvent);
 static void Draw_Preset_Edit_Screen(void);
 static void Exit_Preset_Edit_Mode(bool Save);
 void Process_Preset_Edit_Mode(void);

 #define CURR_VIEW_HOLD_MS    5000U   // how long the key must be held to open the view
 #define CURR_VIEW_WINDOW_MS 90*1000U   // how long the view stays up before auto-closing
 #define CURR_VIEW_REFRESH_MS  300U   // how often the live reading is redrawn while shown

 #define CURR_VIEW_COMPRESSOR 0U
 #define CURR_VIEW_BLOWER     1U

 static volatile bool     CompKey_Press_Active   = false;
 static volatile uint32_t CompKey_Press_Tick     = 0U;
 static volatile bool     CompKey_Hold_Fired     = false;

 static volatile bool     BlowerKey_Press_Active = false;
 static volatile uint32_t BlowerKey_Press_Tick   = 0U;
 static volatile bool     BlowerKey_Hold_Fired   = false;

 static volatile uint8_t  Curr_View_Source      = CURR_VIEW_COMPRESSOR;
 static volatile uint32_t Curr_View_Start_Tick  = 0U;

 static volatile bool     CurrView_Src_Was_Released = false;

 static void Enter_Curr_View_Mode(void);
 static void Draw_Curr_View_Screen(void);
 static void Exit_Curr_View_Mode(void);

#define CT_LIN_K                2.331689f
#define CT_LIN_D                1.486247f
#define CT_RAMP_V_COMPRESSOR    0.30f   // Vout (after x3)
#define CT_RAMP_V_CONDENSER     0.06f   // Vout (no divider)

#define CT_BLOWER_FLOOR_V       0.0002f
#define CT_BLOWER_ULO_K         42.396840f
#define CT_BLOWER_ULO_D         0.153599f
#define CT_BLOWER_CROSS_V       0.033262f

#define CT_BLOWER_BRIDGE_K   16.51f    // 0.0104-0.1V bridge segment
#define CT_BLOWER_BRIDGE_D   0.373f

// ramp slope that meets the linear segment exactly at rv
#define CT_RAMP_K(rv)   ((CT_LIN_K * (rv) + CT_LIN_D) / (rv))

static inline float CT_Vout_To_Amps(float vout, float ramp_v){
    if(vout <= 0.03f){
        return 0.0f;
    }
    if(vout < ramp_v){                      // dead-zone ramp, continuous with linear
        return vout * CT_RAMP_K(ramp_v);
    }
    if(vout < 4.5f){                        // linear region
        return (CT_LIN_K * vout) + CT_LIN_D;
    }
    if(vout <= 8.2f){                       // saturation region (calibrated, up to 25 A)
        return (0.299628f * vout * vout) - (0.316903f * vout) + 7.337446f;
    }
    // Above 25 A: EXTRAPOLATED, not measured
    return 24.885824f + 4.596996f * (vout - 8.2f);
}
static inline float Blower_Vout_To_Amps(float vout){
    if(vout <= 0.0f)                 return 0.0f;
    if(vout < 0.0007f)               return vout * 128.571429f;                    // 0 - 0.09A
    if(vout < 0.0019f)               return vout * 125.000000f + 0.002500f;        // 0.09A - 0.24A
    if(vout < 0.0021f)               return vout * 300.000000f - 0.330000f;        // 0.24A - 0.30A
    if(vout < 0.0027f)               return vout * 116.666667f + 0.055000f;        // 0.30A - 0.37A
    if(vout < 0.0052f)               return vout * 40.000000f  + 0.262000f;        // 0.37A - 0.47A
    if(vout < 0.0104f)               return vout * 9.615385f   + 0.420000f;        // 0.47A - 0.52A
    if(vout < 0.0550f)               return vout * 4.035874f   + 0.478027f;        // 0.52A - 0.70A
    if(vout < 0.1000f)               return vout * 22.666667f  - 0.546667f;        // 0.70A - 1.72A
    if(vout < 4.5f)                  return (2.331689f * vout) + 1.486247f;        // main curve picks up here (continuous: 1.72A)
    if(vout <= 8.2f)                 return (0.299628f*vout*vout) - (0.316903f*vout) + 7.337446f;
    return 24.885824f + 4.596996f * (vout - 8.2f);
}
static inline float ADC_Volts_To_Amps(float volts, Part_t Comp_Or_Else){
    if(Comp_Or_Else == Compressor){
        // compressor has 1/3 divider: pin voltage -> Vout
        return CT_Vout_To_Amps(volts * 3.0f, CT_RAMP_V_COMPRESSOR);
    }
    //blower
    if(Comp_Or_Else == Blower){
          return Blower_Vout_To_Amps(volts);
      }
    // condenser
    return CT_Vout_To_Amps(volts, CT_RAMP_V_CONDENSER);
}
 static void update_state_ADC_Error(void );
 static void update_state_HPSW_Error(void );
 static void update_state_LPSW_Error(void );
 static void update_state_OC_Error(void );

 void LPSW_Error_Handler(bool Error_Set_Reset );
 void HPSW_Error_Handler(bool Error_Set_Reset );
 static void ADC_Error_Handler(bool Error_Set_Reset );
 static void OC_Error_Handler(bool Error_Set_Reset );



 typedef enum
 {
     DISPLAY_NORMAL,
     DISPLAY_ERROR,
     DISPLAY_OFF
 } DisplayState_t;

 static DisplayState_t Prev_Display_State;



 void HMI_Process_Event(HMI_Event_t CurrEvent, ErrorCode_t CurrCode ){
	 if(CurrEvent==Event_NONE){
		 return ;
	 }
	 if(UI_State == UI_Preset_Edit){
	        Handle_Preset_Edit_Event(CurrEvent);
	        return;
	    }
	 if(UI_State == UI_Show_Current){
	        if(CurrEvent == Event_Exit_Current_View){
	            Exit_Curr_View_Mode();     /* same key pressed again -> close now */
	        }
	        /* everything else stays ignored - read-only screen; it also
	         * auto-closes after CURR_VIEW_WINDOW_MS via Process_Curr_View_Mode() */
	        return;
	    }
	switch(CurrEvent){

	    case Event_Show_Current:
	                             Enter_Curr_View_Mode();
	                             break;

	    case Event_Enter_Preset_Mode:
	                             Enter_Preset_Edit_Mode();
	                             break;

	    case Event_Machine_status :

	    	                    if(HMI.status==AC_on){
	    							HMI.status=AC_off;
	    							Backlight_Cntrl(OFF);

	    							//turn off the ac .
	    							}
	    						else if(HMI.status==AC_off){
	    							HMI.status=AC_on;
	    						    HMI.mode=Auto_Mode;
	    						    HMI.compressor_state=Compressor_off;
	    							Backlight_Cntrl(ON);

	    							//turn on the ac .

	    						}

	    	                    EEPROM.ac_state  = (uint8_t)HMI.status;
	    	                   	EEPROM.curr_mode = (uint8_t)HMI.mode;
	                        break;

	     case Event_Mode :
	    	                        if(HMI.mode==Auto_Mode){
	    		                           HMI.mode=Manual_mode;
	    		                           HMI.Blower_state=Blower_on;
	    		                           HMI.user_compressor_state=Compressor_off ;
	    		                           HMI.user_Heater_state=Heater_off;

	    	                                               }
	    	                        else{
	    		                           HMI.mode=Auto_Mode;
	    		                           HMI.compressor_state=Compressor_off;
	    		                           Manual_Mode_Flag=RESET;
	    		                           Manual_Mode_Count=0;
	    	                                               }
	    	                            Systick_Tick_Count_Stagger=0;
	    	                            EEPROM.curr_mode = (uint8_t)HMI.mode;
	    	                           	(void)EEPROM_Write(&EEPROM);
	    	                            Compressor_Min_On_Time_Tick_Count=0;
	    	                            Compressor_Min_On_Time_Flag=RESET ;
	    	                        break;


	   case Event_Increase_Temp :
		                    if( HMI.set_temp>=MAX_TEMP){
		                    	HMI.set_temp=MAX_TEMP;
		                    }
		                    else{
	 	                        HMI.set_temp++;
	 	                        }
		                    EEPROM.set_temp_x10 = Temp_To_Fixed(HMI.set_temp);
	 	                    break;

	   case Event_Decrease_Temp :
		                    if( HMI.set_temp<=MIN_TEMP){
		  		                 HMI.set_temp=MIN_TEMP;
		  		            }
		  		            else{
		  	 	                HMI.set_temp--;
		  	 	                }
		                    EEPROM.set_temp_x10 = Temp_To_Fixed(HMI.set_temp);
	 	 	                break;

	   case Event_Blower :
		                    Forced_Flag=RESET;
	 	 	                if(HMI.Blower_state==Blower_on){
	 	 		            HMI.Blower_state=Blower_off;

	 	 	                                       }
	 	 	                else{
	 	 		            HMI.Blower_state=Blower_on;
	 	 	                                       }
	 	 	 	            break;

	   case Event_User_Heater :
		                    Forced_Flag=RESET;
		 	 	            if(HMI.user_Heater_state==Heater_on){

		 	 		        HMI.user_Heater_state=Heater_off;

		 	 	                                    }
		 	 	            else{
		 	 		        HMI.user_Heater_state=Heater_on;
		 	 		        HMI.user_compressor_state=Compressor_off;
		 	 	                                     }
		 	 	          EEPROM.heater_state = (uint8_t)HMI.heater_state;
		 	 	 	        break;

	 case Event_User_Compressor :
		                    //Systick_Tick_Count_User_State=0U;
		                    Forced_Flag=RESET;
			 	 	        if(HMI.user_compressor_state==Compressor_on){
			 	 		    HMI.user_compressor_state=Compressor_off;
			 	 	                                  }
			 	 	        else{
			 	 		    HMI.user_compressor_state=Compressor_on;
			 	 		    HMI.user_Heater_state=Heater_off;
			 	 		    if(HMI.mode==Manual_mode){
			 	 		    Systick_Tick_Count_Stagger=0U;
			 	 		    }
			 	 	                                  }
			 	 	      EEPROM.user_compressor_state = (uint8_t)HMI.user_compressor_state;

			 	 	        break;
	 case Event_Error :

		                   //turn off compressor call error handler and do troubleshooting steps push error logs into eeprom !!
		                   //push error flags into EEprom too
		                   HMI.error_flag=error_flag_set;

		                   EEPROM.error_present = (uint8_t)HMI.error_flag;
		                  		                   EEPROM.error_code    = (uint8_t)CurrCode;
		                  		                   EEPROM.active_errors = HMI.Active_Errors;
		                  		                   for(uint8_t i=0 ; i< ERORR_COUNT ;i++){
		                  		                   EEPROM.display_error[i] = (uint8_t)HMI.Display_Error_Code[i];
		                  		                   }
		                   if(HMI.mode!=Auto_Mode ){
		                	                    	  HMI.mode=Auto_Mode;
		                	                    	  HMI.compressor_state=Compressor_off;
		                	                    	  Manual_Mode_Flag=RESET;
		                	                    	  Manual_Mode_Count=0;
		                	                    	  Systick_Tick_Count_Stagger=0;
		                	                    	  EEPROM.curr_mode = (uint8_t)HMI.mode;
		                	                      }

			 	 	 	    break;
	 case Event_Error_Clear :
		                  if(HMI.Active_Errors==0){
		                  HMI.error_flag=error_flag_reset;
		                  Prev_Display_Error_Code = 0xFF;
		                  EEPROM.error_code = (uint8_t)Error_None;
		                  Systick_Tick_Count=0U;
		                  }
		                  EEPROM.error_present = (uint8_t)HMI.error_flag;

		                  EEPROM.active_errors = HMI.Active_Errors;
	                      for(uint8_t i=0 ; i< ERORR_COUNT ;i++){
	                    	  EEPROM.display_error[i] = (uint8_t)HMI.Display_Error_Code[i];
	                     		                   }
	                      Compressor_Min_On_Time_Tick_Count=0;
	                      Compressor_Min_On_Time_Flag=RESET ;



		                    break;
	 default:
		                    break ;

	}

}

 void Update_Output(volatile HMI_t *HMI){
	if(HMI->mode==Auto_Mode && HMI->error_flag==error_flag_reset && HMI->status==AC_on){
		//auto mode
		//in auto mode condenser on and blower on and vent off
		Relay_Cntrl(Blower,Blower_on);
		Led_Cntrl(Blower,Blower_on);

		//Relay_Cntrl(Vent,Vent_on);
		Led_Cntrl(Vent,Vent_on);

		//Heater and cooling(compressor/solenoid/condenser) are mutually exclusive
		if(HMI->heater_state==Heater_on){

			Relay_Cntrl(Heater,Heater_on);
			Led_Cntrl(Heater,Heater_on);

			Relay_Cntrl(Compressor,Compressor_off);
			Led_Cntrl(Compressor,Compressor_off);
			Relay_Cntrl(Condenser,Condenser_off);
			Led_Cntrl(Condenser,Condenser_off);
			Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

		}
		else{
					Relay_Cntrl(Heater,Heater_off);
					Led_Cntrl(Heater,Heater_off);
		}

		if(HMI->heater2_state==Heater_on){

				Relay_Cntrl(Heater2,Heater_on);

				Relay_Cntrl(Compressor,Compressor_off);
				Led_Cntrl(Compressor,Compressor_off);
				Relay_Cntrl(Condenser,Condenser_off);
				Led_Cntrl(Condenser,Condenser_off);
				Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

			}
			else{
						Relay_Cntrl(Heater2,Heater_off);
						Led_Cntrl(Heater2,Heater_off);
			}

					//Condenser fan follows the compressor
					//stays energised through on , only drops with the compressor itself
			        //Compressor relay is only energised once fully ON - the wait_to_on/wait_to_off
					//states are the 3-min short-cycle-protection buffers timed in SysTick_Handler

					if(HMI->compressor_state==Compressor_on){
						Relay_Cntrl(Condenser,Condenser_on);
						Led_Cntrl(Condenser,Condenser_on);

						if(Systick_Tick_Count_Stagger>=COMPRESSOR_STAGGER_DELAY_MS){
							Relay_Cntrl(Compressor,Compressor_on);
							Led_Cntrl(Compressor,Compressor_on);
						}
						else{
							Relay_Cntrl(Compressor,Compressor_off);
							Led_Cntrl(Compressor,Compressor_off);
						}
					}
					else{
						Relay_Cntrl(Condenser,Condenser_off);
						Led_Cntrl(Condenser,Condenser_off);
						Relay_Cntrl(Compressor,Compressor_off);
						Led_Cntrl(Compressor,Compressor_off);
					}




					//Solenoid valve
					// - ON through the 3-min pre-start buffer, to build pressure ahead of compressor start
					// - stays ON for 10s after the compressor actually switches ON
					// - ON again once temp is within 0.5C of T_SET while still cooling (about to shut off)
					// - ON through the 3-min pre-stop buffer
					// - OFF the instant the compressor is fully OFF
					switch(HMI->compressor_state){

						case Compressor_wait_to_on:
							Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_on);
							break;

						case Compressor_on:
							if(Systick_Tick_Count_Stagger<TICK_COUNT_10SEC){
								Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_on);
							}
							else{
								Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
							}
							break;

						case Compressor_wait_to_off:
							Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
							break;

						case Compressor_off:
						default:
							Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
							break;
					}





	}



	else if (HMI->mode==Manual_mode&&HMI->error_flag==error_flag_reset && HMI->status==AC_on){
		         //manual mode- every part is user-controlled, no hysteresis
	             //manual mode is just for testing/maintaince purpose automatic temp control algo is disabled here !!
                 //manual mode has a timer of 3 mins user can do whaterver he/she wants to do in 3 mins after
		         // 3 mins has completed control will exit through manual mode
                 // no seperate control for solenoid valve
		if(Manual_Mode_Count<TICK_COUNT_3MINS){

			if(Manual_Mode_Flag==RESET){
					       Manual_Mode_Flag=SET;
					  }


			if(HMI->Blower_state==Blower_on){
							//Blower on
						Relay_Cntrl(Blower,Blower_on);
						Led_Cntrl(Blower,Blower_on);


								}
			else if(HMI->Blower_state==Blower_off) {
							//Blower off
						Relay_Cntrl(Blower,Blower_off);
						Led_Cntrl(Blower,Blower_off);
							    }
			//Vent on
			           // Relay_Cntrl(Vent,Vent_on);
						Led_Cntrl(Vent,Vent_on);


						//heater : user-controlled
			if(HMI->user_Heater_state==Heater_on){
				//heater on

				        Relay_Cntrl(Compressor,Compressor_off);
				        Led_Cntrl(Compressor,Compressor_off);
				        Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
						Relay_Cntrl(Heater,Heater_on);
						Relay_Cntrl(Heater2,Heater_on);
						Led_Cntrl(Heater,Heater_on);
						Relay_Cntrl(Condenser,Condenser_off);
						Led_Cntrl(Condenser,Condenser_off);
						Relay_Cntrl(Blower,Blower_on);
						Led_Cntrl(Blower,Blower_on);
						HMI->user_Heater_state=Heater_on;
						HMI->user_compressor_state=Compressor_off;
						HMI->Blower_state=Blower_on;

				}
			else {
				//heater off

						Relay_Cntrl(Heater,Heater_off);
						Relay_Cntrl(Heater2,Heater_off);
						Led_Cntrl(Heater,Heater_off);
						HMI->user_Heater_state=Heater_off;


				}

			//Compressor : user-controlled - must read user_compressor_state (the manual toggle
			//driven by Event_User_Compressor), NOT the auto-hysteresis compressor_state
			if(HMI->user_compressor_state==Compressor_on)
							{
				        Relay_Cntrl(Heater,Heater_off);
				        Relay_Cntrl(Heater2,Heater_off);
						Led_Cntrl(Heater,Heater_off);

						 //condenser + solenoid ON immediately (same pressure-balancing sequence as auto mode)
						Relay_Cntrl(Condenser,Condenser_on);
						Led_Cntrl(Condenser,Condenser_on);


						//compressor starts 10s after condenser/solenoid switch on
						if(Systick_Tick_Count_Stagger>=TICK_COUNT_10SEC){
							Relay_Cntrl(Compressor,Compressor_on);
							Led_Cntrl(Compressor,Compressor_on);

							//solenoid stays on 5s more after the compressor is actually on, then closes
							if(Systick_Tick_Count_Stagger>=(TICK_COUNT_10SEC+COMPRESSOR_STAGGER_DELAY_MS)){
								Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
							}
						}
						else{
							Relay_Cntrl(Compressor,Compressor_off);
							Led_Cntrl(Compressor,Compressor_off);
							Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_on);
						}

						Relay_Cntrl(Blower,Blower_on);
						Led_Cntrl(Blower,Blower_on);
						HMI->user_Heater_state=Heater_off;
						HMI->user_compressor_state=Compressor_on;
						HMI->Blower_state=Blower_on;


				}
			else{

						Relay_Cntrl(Compressor,Compressor_off);
						Led_Cntrl(Compressor,Compressor_off);
						Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
						//condenser off
						Relay_Cntrl(Condenser,Condenser_off);
						Led_Cntrl(Condenser,Condenser_off);
						HMI->user_compressor_state=Compressor_off;


			}

	       }
		else{
			 Manual_Mode_Count=0;
			 Manual_Mode_Flag=RESET;
			 HMI->mode=Auto_Mode;
			 Systick_Tick_Count_Stagger=0;
			 HMI->compressor_state=Compressor_off;



			}

		}

	else{
		//either error has occured or machine state if off
		if(HMI->status==AC_off){
			//condenser off
					  Relay_Cntrl(Condenser,Condenser_off);
					  Led_Cntrl(Condenser,Condenser_off);
					//Blower on
			      	  Relay_Cntrl(Blower,Blower_off);
					  Led_Cntrl(Blower,Blower_off);
				    //Vent off
					  //Relay_Cntrl(Vent,Vent_on);
					  Led_Cntrl(Vent,Vent_off);
					//heater off
					  Relay_Cntrl(Heater,Heater_off);
					  Relay_Cntrl(Heater2,Heater_off);
					  Led_Cntrl(Heater,Heater_off);
					 //compressor off
					  Relay_Cntrl(Compressor,Compressor_off);
					  Led_Cntrl(Compressor,Compressor_off);
					  //solenoid valve off
					  Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

		}

else{

	if((HMI->Active_Errors & ((1U<<ADC_Active_Error_Bit)|(1U<<OC_Active_Error_Bit))) != 0U){
	    // force heater/heater2 off here, once, regardless of which
	    // compressor-side handler ends up running below
		HMI->heater_state=Heater_off;
		HMI->heater2_state=Heater_off;
		Relay_Cntrl(Heater,Heater_off);
		Relay_Cntrl(Heater2,Heater_off);
		Led_Cntrl(Heater,Heater_off);

	}
	          //error condition
	         //compressor overcurrent error-only blower on
			 if((HMI->Active_Errors>>OC_Active_Error_Bit)&0x01){
				//everything off except blower
				update_state_OC_Error();

						}

             //ADC error -compressor on for 7 mins compressor off 3 mins do it in cycles
			 else if((HMI->Active_Errors>>ADC_Active_Error_Bit)&0x01){
				//everything off except blower
				update_state_ADC_Error();

			}
			//LPSW error -only blower on
			else if((HMI->Active_Errors>>LPSW_Active_Error_Bit)&0x01){
				//everything off except blower
				update_state_LPSW_Error();

			}
			//HPSW error -only blower on
			else if((HMI->Active_Errors>>HPSW_Active_Error_Bit)&0x01){
				//everything off except blower
				update_state_HPSW_Error();

			}


		}


	}

}

 void Update_Compressor_State(volatile HMI_t *HMI){
	 if(HMI->error_flag == error_flag_set)
	 {
	     return;
	 }
	 if(HMI->curr_temp<=16.0f){
		 Systick_Tick_Count = 0U;
		 HMI->compressor_state = Compressor_off;
		 Compressor_Min_On_Time_Tick_Count=0;
		 Compressor_Min_On_Time_Flag=RESET ;
		 return ;
	 }

	 if(HMI->mode==Auto_Mode){
	 if (HMI->curr_temp >= (HMI->set_temp + 2))
	    {
	        if (HMI->compressor_state == Compressor_off ||HMI->compressor_state==Compressor_wait_to_off)
	        {
	        	Systick_Tick_Count = 0U;
	            HMI->compressor_state = Compressor_wait_to_on;
	        }
	    }
	 //if initalily room temp was lower than set temp and user then increases the set temp this will trip the comp wait to on condition
	 //an dset it to off
	    else if (HMI->curr_temp <= HMI->set_temp && (Compressor_Min_On_Time_Tick_Count>=TICK_COUNT_3MINS || HMI->compressor_state!=Compressor_on ))
	    {
	    	if(HMI->compressor_state==Compressor_on||HMI->compressor_state==Compressor_wait_to_on){
	    		Systick_Tick_Count = 0U;
	    		HMI->compressor_state = Compressor_off;
	    		Compressor_Min_On_Time_Tick_Count=0;
	    		Compressor_Min_On_Time_Flag=RESET ;

	    	}
	    }

	    else {
	    	    	//Do nothing previous state is hold in hysterisis region
	    	 }

	 }

}
 void Update_Heater_State(volatile HMI_t *HMI){
	 bool Heater_Blocking_Error = (HMI->Active_Errors &
	                                ((1U<<ADC_Active_Error_Bit)|(1U<<OC_Active_Error_Bit))) != 0U;

	 if (HMI->mode != Auto_Mode || Heater_Blocking_Error)
	        return;

	   /* First automatic heater activation after power-up */
	    if (Heater_First_Boot == RESET)
	    {
	        if (HMI->curr_temp <= Heater_Cut_On_Temp)
	        {
	            Heater_First_Boot = SET;

	        }
	        else
	        return;

	    }
	    else
     {
		        //heater ON once temp drops to/under the fixed low-temp floor (16C), with a 0.5C
		        //hysteresis buffer so it doesn't chatter right at the threshold
		 		if(HMI->curr_temp<=(HMI->set_temp-HEATER_HYSTERESIS)){
		 			HMI->heater_state=Heater_on;
		 			}
		 		//heater OFF once temp climbs back within 0.5C of T_SET , or hits the
		 		//absolute safety ceiling (24C) - whichever is reached first
		 		else if(HMI->curr_temp>=HMI->set_temp){
		 					HMI->heater_state=Heater_off;
		 					//Heater_First_Boot=RESET;
		 					}

		 		else {
		 		//Do nothing previous state is hold in hysterisis region
		 			    	 }
     }


	    // heater 2 will turn on if room temp goes below 10 degrees
	    if(HMI->curr_temp<=(HEATER2_ON_TEMP)){
	    	HMI->heater2_state=Heater_on;
	    }
	    else if(HMI->curr_temp>=(HEATER2_ON_TEMP+0.5f)){
	    	HMI->heater2_state=Heater_off;
	    }
	    else{

	    }

 }

 void Update_Display(HMI_t HMI){
	 if(UI_State!=UI_Normal) return;

 	 DisplayState_t Current_State;
 	 static uint32_t Prev_Manual_Remaining_Sec = 0xFFFFFFFFU;

 	 // determine the state
 	     if(HMI.error_flag!=error_flag_set&&HMI.status == AC_on)
 	     {
 	         Current_State = DISPLAY_NORMAL;
 	     }
 	     else if(HMI.status == AC_off)
 	     {
 	         Current_State = DISPLAY_OFF;
 	     }
 	     else
 	     {
 	         Current_State = DISPLAY_ERROR;
 	     }

 	     if(Current_State != Prev_Display_State)
 	     {
 	         LCD_Clear();
 	         Prev_Display_State = Current_State;
 	         Prev_Mode      = -1;
 	         Prev_Set_Temp  = -1;
 	         Prev_Curr_Temp = -1;
 	         Prev_Manual_Remaining_Sec = 0xFFFFFFFFU;
 	         Prev_Display_Error_Code = 0xFF;
 	     }

    if(HMI.error_flag!=error_flag_set&&HMI.status==AC_on){
 		 Current_State=DISPLAY_NORMAL;
 	const char* Display_Mode;

    if(HMI.mode!=Prev_Mode ||(HMI.mode==Manual_mode&&Forced_Flag==RESET) ){
    if(HMI.mode!=Prev_Mode )LCD_Clear();
 	if(HMI.mode==Auto_Mode){
 	Display_Mode="   AUTO MODE    ";
 	}
 	else {
 		if(HMI.user_compressor_state==Compressor_on)
 	        Display_Mode=" FORCED COOLING ";
 		else if(HMI.user_Heater_state==Heater_on)
 			Display_Mode=" FORCED HEATING ";
 		else
 			Display_Mode=" FORCED BLOWER  ";

 		Forced_Flag=SET;
 	}

 	Prev_Mode=HMI.mode;
 	LCD_String_XY(0, 0, Display_Mode);

 	//line 1 layout differs between the two modes - force it to redraw on
 	//the mode-change edge so stale characters from the other layout don't linger
 	Prev_Set_Temp = -1;
 	Prev_Curr_Temp = -1;
 	Prev_Manual_Remaining_Sec = 0xFFFFFFFFU;
    }

    char Display_Buf[17];

    if(HMI.mode==Auto_Mode){

 	   if((uint8_t)HMI.set_temp!=Prev_Set_Temp){
 		snprintf(Display_Buf,sizeof(Display_Buf)," SET %d ",(uint8_t)HMI.set_temp);
 		LCD_String_XY(1, 0, Display_Buf);
 		Prev_Set_Temp=HMI.set_temp;
 	   }
 	   if(HMI.curr_temp != Prev_Curr_Temp){

 		  snprintf(Display_Buf, sizeof(Display_Buf),
 		           "AIR %-3d ",
 		           (int8_t)HMI.curr_temp);

 		  LCD_String_XY(1, 9, Display_Buf);

 		  Prev_Curr_Temp = HMI.curr_temp;
 	   }
    }
    else { // Manual_mode
 	   uint32_t remaining_ms = (Manual_Mode_Count < TICK_COUNT_3MINS)
 	                             ? (TICK_COUNT_3MINS - Manual_Mode_Count) : 0U;
 	   uint16_t remaining_sec = remaining_ms / 1000U;

 	   if(remaining_sec != Prev_Manual_Remaining_Sec){
 		snprintf(Display_Buf,sizeof(Display_Buf),"%03d",
 		         (uint8_t)(remaining_sec));
 		LCD_String_XY(1, 2, Display_Buf);
 		Prev_Manual_Remaining_Sec=remaining_sec;
 	   }
 	   if(HMI.curr_temp != Prev_Curr_Temp){
 		snprintf(Display_Buf,sizeof(Display_Buf),"AIR %-3d",(int8_t)HMI.curr_temp);
 		LCD_String_XY(1, 8, Display_Buf);
 		Prev_Curr_Temp=HMI.curr_temp;
 	   }
    }
 	 }
 	 else if(HMI.status==AC_off){
 		 Current_State = DISPLAY_OFF;
 	 }
 	 else{
 		 Current_State = DISPLAY_ERROR;
 		 Error_Display_Handler();
          }
 }
 void HMI_Init(HMI_t *HMI ){
	Backlight_Cntrl(ON);

	if(!EEPROM_Read(&First_EEPROM_Data)){
     // first-ever boot  - set defaults

    HMI->set_temp=25.00f;
    HMI->user_compressor_state=Compressor_on;
	HMI->status=AC_on;
	HMI->mode=Auto_Mode;
	HMI->compressor_state=Compressor_off;
	HMI->condenser_state=Condenser_off;
	HMI->curr_temp=25.00f;
    HMI->heater_state=Heater_off;
    HMI->vent_state=Vent_off;
    HMI->Blower_state=Blower_on;
    HMI->error_flag=error_flag_reset;
    HMI->Compressor_Error_State=Compressor_on;
    HMI->user_Heater_state=Heater_off;
    HMI->OC_Current_Val=10.0f;
    HMI->OC_Time_Val=60000U;
    HMI->heater2_state=Heater_off;

    // push defaults into the RAM shadow

    EEPROM.set_temp_x10          = Temp_To_Fixed(HMI->set_temp);
    EEPROM.ac_state               = (uint8_t)HMI->status;
    EEPROM.curr_mode              = (uint8_t)HMI->mode;
    EEPROM.condenser_state        = (uint8_t)HMI->condenser_state;
    EEPROM.user_compressor_state  = (uint8_t)HMI->user_compressor_state;
    EEPROM.curr_temp_x10          = Temp_To_Fixed(HMI->curr_temp);
    EEPROM.heater_state           = (uint8_t)HMI->heater_state;
    EEPROM.vent_state             = (uint8_t)HMI->vent_state;
    EEPROM.error_present          = (uint8_t)HMI->error_flag;
    EEPROM.active_errors          = HMI->Active_Errors;
    EEPROM.oc_current_x100        = Amps_To_Fixed(HMI->OC_Current_Val);
    EEPROM.oc_time_ms             = Millis_To_Fixed(HMI->OC_Time_Val);
    EEPROM_Write(&EEPROM);
    }
	else{
	//these variables must be restored from eeprom !!

	    HMI->set_temp=Fixed_To_Temp(First_EEPROM_Data.set_temp_x10);
		HMI->status=AC_on;
		HMI->mode=Auto_Mode;
	    HMI->condenser_state=(Condenser_t)First_EEPROM_Data.condenser_state;
	    HMI->user_compressor_state=Compressor_off ;
		HMI->curr_temp=Fixed_To_Temp(First_EEPROM_Data.curr_temp_x10);
	    HMI->heater_state=Heater_off;
	    HMI->vent_state=(Vent_t)First_EEPROM_Data.vent_state;
	    HMI->error_flag=(error_flag_t)First_EEPROM_Data.error_present;
	    HMI->Blower_state=Blower_on;
	    HMI->Compressor_Error_State=Compressor_off;
	    HMI->user_Heater_state=Heater_off;
	    HMI->Active_Errors=First_EEPROM_Data.active_errors;
	    HMI->OC_Current_Val=Fixed_To_Amps(First_EEPROM_Data.oc_current_x100);
	    HMI->OC_Time_Val=Fixed_To_Millis(First_EEPROM_Data.oc_time_ms);
	    for(uint8_t i=0;i<ERORR_COUNT;i++){
	    HMI->Display_Error_Code[i]=(ErrorCode_t)First_EEPROM_Data.display_error[i];
	    }
    HMI->compressor_state=Compressor_off;
    HMI->heater2_state=Heater_off;


    EEPROM = First_EEPROM_Data;

	}

}

void Relay_Cntrl( Part_t part,bool Enable){
	switch(part){
	//R1-PTB1-solenoid valve
	//R2-PTB0-Heater2
	//R3-PTC9-Heater

	//R4-PTC8-Reserve
	//R5-PTA7-Blower
	//R6-PTA6-Condenser
	//R7-PTE7-Compressor

	case Condenser :
		if(Enable){
			PINS_DRV_SetPins(IP_PTA , 1U<<6);
		}
		else{
			PINS_DRV_ClearPins(IP_PTA , 1U<<6);
		}
	break ;

	case Compressor :
		if(Enable){
			PINS_DRV_SetPins(IP_PTE , 1U<<7);
		}
		else{
			PINS_DRV_ClearPins(IP_PTE , 1U<<7);
		}
	break ;

	case Blower :
		if(Enable){
			PINS_DRV_SetPins(IP_PTA , 1U<<7);
		}
		else{
			PINS_DRV_ClearPins(IP_PTA , 1U<<7);
		}
	break ;

	case Heater :
		if(Enable){
			PINS_DRV_SetPins(IP_PTC , 1U<<9);
		}
		else{
			PINS_DRV_ClearPins(IP_PTC , 1U<<9);
		}
	break ;

	case Heater2 :
			if(Enable){
				PINS_DRV_SetPins(IP_PTB, 1U<<0);
			}
			else{
				PINS_DRV_ClearPins(IP_PTB , 1U<<0);
			}
		break ;

	case Solenoid_Valve :
		if(Enable){
			PINS_DRV_SetPins(IP_PTB , 1U<<1);
		}
		else{
			PINS_DRV_ClearPins(IP_PTB , 1U<<1);
		}
	break ;

	default :
	break;

	}
}


void Led_Cntrl( Part_t part,bool Enable){
//PTB7 -BLOWER
//PTB6 -compressor
//PTE3-condenser
//PTD16-vent
//PTD15-heater
	switch(part){

		case  Condenser :
			if(Enable){
				PINS_DRV_ClearPins(IP_PTE , 1U<<3);

			}
			else{

				PINS_DRV_SetPins(IP_PTE , 1U<<3);
			}

		break ;

		case  Compressor :
			if(Enable){
				PINS_DRV_ClearPins(IP_PTB , 1U<<6);


			}
			else{
				PINS_DRV_SetPins(IP_PTB , 1U<<6);
			}

	    break ;
		case Blower :
			if(Enable){
				PINS_DRV_ClearPins(IP_PTB , 1U<<7);


			}
			else{
				PINS_DRV_SetPins(IP_PTB , 1U<<7);
			}

		break ;

		case Heater :
			if(Enable){
				PINS_DRV_ClearPins(IP_PTD , 1U<<15);


			}
			else{
				PINS_DRV_SetPins(IP_PTD , 1U<<15);
			}
		break ;

		case Vent :
			if(Enable){
				PINS_DRV_ClearPins(IP_PTD , 1U<<16);


			}
			else{
				PINS_DRV_SetPins(IP_PTD , 1U<<16);

			}
		break ;


		default :
		break;


		}



}

void SysTick_Handler(void){
	Global_Tick_Count++;
	Buttons_Poll_1ms();   // confirm-after-quiet debounce - see GPIO.c
	if(HMI.error_flag==error_flag_reset){
	if(HMI.mode==Auto_Mode){
	if(HMI.compressor_state==Compressor_wait_to_on || HMI.compressor_state==Compressor_wait_to_off)
	{

		Systick_Tick_Count++;
	if(Systick_Tick_Count>=COMPRESSOR_DELAY_MS){

		if(HMI.compressor_state==Compressor_wait_to_on){
		HMI.compressor_state=Compressor_on;
		/* compressor has just switched ON - start the solenoid's 10s post-start hold (red note, row 13) */
		Systick_Tick_Count_Stagger=0U;
		Compressor_Min_On_Time_Flag=SET ;

	     }
		else if(HMI.compressor_state==Compressor_wait_to_off){
			HMI.compressor_state=Compressor_off;

	     }

		Systick_Tick_Count=0U;

	}
	}
	else if(HMI.compressor_state==Compressor_on){
			/* keep counting while running so Update_Output can tell whether we're still
			 * inside the 10s post-start solenoid hold window  */
			if(Systick_Tick_Count_Stagger<TICK_COUNT_10SEC){
				Systick_Tick_Count_Stagger++;
			}
		}

	}
	else{

		//Manual mode
				if(HMI.user_compressor_state==Compressor_on){
					if(Systick_Tick_Count_Stagger<TICK_COUNT_20SEC){
						Systick_Tick_Count_Stagger++;
					}
				}


	}

	}

	//either error condition or just increasing tick count based on flags set .
	if((HMI.Active_Errors>>ADC_Active_Error_Bit)&0x01){

		Systick_Tick_Count_ADC_Error++;

	}

	if((HMI.Active_Errors>>ADC_Active_Error_Bit)&0x01){

			Systick_Tick_Count_Stagger++;

	}
	if(Check_Status_Flag){
			Compressor_Overcurrent_Time_ms++;
		}

	if(CCIF_TIMEOUT_FLAG){
		CCIF_TIMEOUT_COUNT++;
	}
	if(EEERDY_TIMEOUT_FLAG){
		EEERDY_TIMEOUT_COUNT++;
		}
	if(LPIT_Timeout_Flag){
		LPIT_Timeout_Count++;
		}
	if(ADC_Init_Timeout_Flag){
		ADC_Init_Timeout_Count++;
		}
	if(ADC_Bsy_Timeout_Flag){
		ADC_Bsy_Timeout_Count++;
		}
	if(ADC_Timeout_Flag){
		ADC_Timeout_Count++;
			}
	if(EEPROM_Timeout_Flag){
		EEPROM_Timeout_Count++;
				}
	if(EEPROM_Write_Timeout_Flag){
		EEPROM_Write_Timeout_Count++;
				}
	if(Manual_Mode_Flag){
		Manual_Mode_Count++;
					}
	if(Compressor_Min_On_Time_Flag==SET){
		Compressor_Min_On_Time_Tick_Count++;
						}

	if((Global_Tick_Count-Press_Start_Tick)>=LONG_PRESS_MS && Long_Press_Flag==SET ){
			           //long press detected !! change current mode .
			           //belt-and-suspenders: with the fix in GPIO.c this flag can no
			           //longer get stranded SET by a lost release edge, but re-checking
			           //the live pin here costs nothing and means this line can never
			           //fire a mode toggle unless PWR is still physically held down.
			           if((PINS_DRV_ReadPins(IP_PTB)>>SW_PIN_PWR)&0x01U){
			        	   Event_Post(Event_Mode, Error_None);
			           }
			           Long_Press_Flag=RESET;

			                  }

	if(UI_State == UI_Normal){
	    bool TempInc_Held = (PINS_DRV_ReadPins(IP_PTB) >> TEMP_INC_FLAG)      & 0x01U;
	    bool CompSw_Held  = (PINS_DRV_ReadPins(IP_PTC) >> COMPRESSOR_SW_FLAG) & 0x01U;
	    bool BlowerSw_Held= (PINS_DRV_ReadPins(IP_PTD) >> BLOWER_SW_FLAG)     & 0x01U;

	    if(TempInc_Held && CompSw_Held){
	    	   OK_Key_Locked = true;
	        if(!Preset_Combo_Active){
	            Preset_Combo_Active    = true;
	            Preset_Combo_Start_Tick = Global_Tick_Count;
	        }
	        else if(!Preset_Combo_Fired &&
	                (Global_Tick_Count - Preset_Combo_Start_Tick) >= PRESET_ENTRY_HOLD_MS){
	            Preset_Combo_Fired = true;
	            Event_Post(Event_Enter_Preset_Mode, Error_None);
	        }
	        /* combo is taking this press - don't also let the lone-key
	         * tap/hold tracking below fire a toggle or a current view */
	        CompKey_Press_Active = false;
	    }
	    else{
	        Preset_Combo_Active = false;   /* release at any point -> clean reset, nothing to "clear" */
	        Preset_Combo_Fired  = false;

	        /* ---- Compressor key: short tap = toggle compressor,
	         *      5s continuous hold = show compressor + condenser current.
	         * No release interrupt on this pin, so we poll it directly here
	         * and decide the outcome on release (tap) or on hitting the hold
	         * threshold while still held down (hold) - same idea as PWR's
	         * short/long press split above, just level-polled instead of
	         * edge-driven. */
	        if(CompSw_Held){
	            if(!CompKey_Press_Active){
	                CompKey_Press_Active = true;
	                CompKey_Press_Tick   = Global_Tick_Count;
	                CompKey_Hold_Fired   = false;
	            }
	            else if(!CompKey_Hold_Fired &&
	                    (Global_Tick_Count - CompKey_Press_Tick) >= CURR_VIEW_HOLD_MS){
	                CompKey_Hold_Fired = true;
	                Curr_View_Source   = CURR_VIEW_COMPRESSOR;
	                Event_Post(Event_Show_Current, Error_None);
	            }
	        }
	        else{
	            if(CompKey_Press_Active && !CompKey_Hold_Fired && !OK_Key_Locked){
	            	Event_Post(Event_User_Compressor, Error_None);  // genuine short tap-release
	            }
	            CompKey_Press_Active = false;
	        }

	        /* ---- Blower key: short tap = toggle blower,
	         *      5s continuous hold = show blower current. Same pattern. */
	        if(BlowerSw_Held){
	            if(!BlowerKey_Press_Active){
	                BlowerKey_Press_Active = true;
	                BlowerKey_Press_Tick   = Global_Tick_Count;
	                BlowerKey_Hold_Fired   = false;
	            }
	            else if(!BlowerKey_Hold_Fired &&
	                    (Global_Tick_Count - BlowerKey_Press_Tick) >= CURR_VIEW_HOLD_MS){
	                BlowerKey_Hold_Fired = true;
	                Curr_View_Source     = CURR_VIEW_BLOWER;
	                Event_Post(Event_Show_Current, Error_None);
	            }
	        }
	        else{
	            if(BlowerKey_Press_Active && !BlowerKey_Hold_Fired){
	            	Event_Post(Event_Blower, Error_None);  // genuine short tap-release
	            }
	            BlowerKey_Press_Active = false;
	        }
	    }
	}
	else if(UI_State == UI_Show_Current){
	    /* Only the key that opened this screen can close it, and only on a
	     * fresh press - i.e. it must be seen released at least once first.
	     * Level-polled the same way the hold-to-open detection above is,
	     * deliberately not routed through the edge/debounce path in GPIO.c. */
	    bool SrcKey_Held = (Curr_View_Source == CURR_VIEW_COMPRESSOR)
	                        ? ((PINS_DRV_ReadPins(IP_PTC) >> COMPRESSOR_SW_FLAG) & 0x01U)
	                        : ((PINS_DRV_ReadPins(IP_PTD) >> BLOWER_SW_FLAG)     & 0x01U);

	    if(!SrcKey_Held){
	        CurrView_Src_Was_Released = true;        /* armed: key has been let go since opening */
	    }
	    else if(CurrView_Src_Was_Released){
	    	Event_Post(Event_Exit_Current_View, Error_None);         /* fresh press after release -> close now */
	        CurrView_Src_Was_Released = false;       /* consume so it can't re-fire every tick */
	    }
	}
	else if(UI_State == UI_Preset_Edit){
	    /* Compressor key doubles as "OK" here (advance MAX CURRENT -> WAIT
	     * TIME -> save+exit). Needs its own poll because the generator above
	     * only runs for UI_State==UI_Normal. Same release-then-press gating
	     * as the current-view close, so releasing the entry-combo keys can't
	     * itself be mistaken for an OK press. */
	    bool CompSw_Held = (PINS_DRV_ReadPins(IP_PTC) >> COMPRESSOR_SW_FLAG) & 0x01U;

	    if(!CompSw_Held){
	        PresetEdit_CompKey_Was_Released = true;
	    }
	    else if(PresetEdit_CompKey_Was_Released){
	    	Event_Post(Event_User_Compressor, Error_None);          /* OK - confirm/advance/save */
	        PresetEdit_CompKey_Was_Released = false;
	    }
	}

}

void Error_Handler(HMI_Event_t ev, ErrorCode_t code){
if(ev==Event_Error){
	switch(code){
	case Error_Event_LPSW: LPSW_Error_Handler(Error_Set); break;
	case Error_Event_HPSW: HPSW_Error_Handler(Error_Set); break;
	case Error_Event_ADC :  ADC_Error_Handler(Error_Set); break;
	case Error_Event_OC :   OC_Error_Handler(Error_Set);  break;
	default: break;
	}
}
else if(ev==Event_Error_Clear){
	switch(code){
	case Error_LPSW_Clear: LPSW_Error_Handler(Error_Reset); break;
	case Error_HPSW_Clear: HPSW_Error_Handler(Error_Reset); break;
	case Error_ADC_Clear :  ADC_Error_Handler(Error_Reset); break;
	case Error_OC_Clear :   OC_Error_Handler(Error_Reset);  break;
	default: break;
	}
}
}

void LPSW_Error_Handler(bool Error_Set_Reset ){
if(Error_Set_Reset==Error_Set){
	Prev_Compressor_State=HMI.compressor_state;
	HMI.error_flag = error_flag_set;
    HMI.Display_Error_Code[LPSW_ERROR_INDEX]=Error_Event_LPSW;
    HMI.Active_Errors&=~(1<<LPSW_Active_Error_Bit);
    HMI.Active_Errors|=(1<<LPSW_Active_Error_Bit);
    HMI.Active_Errors&=(Active_Error_Mask);
}
else if(Error_Set_Reset==Error_Reset){
	HMI.Active_Errors&=~(1<<LPSW_Active_Error_Bit);
	HMI.Active_Errors&=(Active_Error_Mask);
	if(HMI.Active_Errors==0){
	HMI.error_flag = error_flag_reset;

     if(Prev_Compressor_State==Compressor_on){
		HMI.compressor_state=Compressor_wait_to_on;
		 Systick_Tick_Count = 0U;
	}
	else{
		HMI.compressor_state=Prev_Compressor_State;
	}
	}
}


}
void HPSW_Error_Handler(bool Error_Set_Reset){
if(Error_Set_Reset==Error_Set){
	Prev_Compressor_State=HMI.compressor_state;
	HMI.error_flag = error_flag_set;
	HMI.Display_Error_Code[HPSW_ERROR_INDEX]=Error_Event_HPSW;
	HMI.Active_Errors&=~(1<<HPSW_Active_Error_Bit);
	HMI.Active_Errors|=(1<<HPSW_Active_Error_Bit);
	HMI.Active_Errors&=(Active_Error_Mask);
}
else if(Error_Set_Reset==Error_Reset){
	HMI.Active_Errors&=~(1<<HPSW_Active_Error_Bit);
	HMI.Active_Errors&=(Active_Error_Mask);
	if(HMI.Active_Errors==0){
	HMI.error_flag = error_flag_reset;
	if(Prev_Compressor_State==Compressor_on){
	HMI.compressor_state=Compressor_wait_to_on;
	 Systick_Tick_Count = 0U;
	}
	else{
	HMI.compressor_state=Prev_Compressor_State;
	}
	}
}

}


void ADC_Error_Handler(bool Error_Set_Reset ){


	if(Error_Set_Reset==Error_Set){

        bool already_active = (HMI.Active_Errors & (1<<ADC_Active_Error_Bit)) != 0;

        if(!already_active){
            Prev_Compressor_State = HMI.compressor_state;
            HMI.Compressor_Error_State = Compressor_off;
        }


		HMI.error_flag = error_flag_set;
		HMI.Display_Error_Code[ADC_ERROR_INDEX]=Error_Event_ADC;
		HMI.Active_Errors&=~(1<<ADC_Active_Error_Bit);
		HMI.Active_Errors|=(1<<ADC_Active_Error_Bit);
		HMI.Active_Errors&=(Active_Error_Mask);


	}
	else if(Error_Set_Reset==Error_Reset){
		HMI.Active_Errors&=~(1<<ADC_Active_Error_Bit);
		HMI.Active_Errors&=(Active_Error_Mask);
		Systick_Tick_Count_ADC_Error=0;
	if(HMI.Active_Errors==0){
		HMI.error_flag = error_flag_reset;

			if(Prev_Compressor_State==Compressor_on){
			HMI.compressor_state=Compressor_wait_to_on;
			 Systick_Tick_Count = 0U;
			}
			else{
			HMI.compressor_state=Prev_Compressor_State;
			}
	}
	}


}

void OC_Error_Handler(bool Error_Set_Reset ){
	//Compressor_Overcurrent_Time_ms=0;
	if(Error_Set_Reset==Error_Set){
		bool already_active = (HMI.Active_Errors & (1<<OC_Active_Error_Bit)) != 0;
		if(!already_active){
		Prev_Compressor_State=HMI.compressor_state;
		if(HMI.mode==Auto_Mode){
		HMI.Compressor_Error_State=HMI.compressor_state;
		}
		else{
		HMI.Compressor_Error_State=HMI.user_compressor_state;
		}


		}
		HMI.error_flag = error_flag_set;
		HMI.Display_Error_Code[OC_ERROR_INDEX]=Error_Event_OC;
		HMI.Active_Errors&=~(1<<OC_Active_Error_Bit);
		HMI.Active_Errors|=(1<<OC_Active_Error_Bit);
		HMI.Active_Errors&=(Active_Error_Mask);
	}
	else if(Error_Set_Reset==Error_Reset){
		HMI.Active_Errors&=~(1<<OC_Active_Error_Bit);
		HMI.Active_Errors&=(Active_Error_Mask);
		Compressor_Overcurrent_Time_ms=0;
		Check_Status_Flag=RESET;
	if(HMI.Active_Errors==0){
		HMI.error_flag = error_flag_reset;
		 if(OC_Compressor_Tripped){
		// it really did run the full 1 min and got shut off - force a FULL fresh delay
		   HMI.compressor_state=Compressor_off;  // Systick_Tick_Count already zeroed at the trip itself
		   OC_Compressor_Tripped=false;
		            }
		 else{
		 // cleared before 1 min - relay was never touched, so just resume exactly as it was
		   HMI.compressor_state=Prev_Compressor_State;
		            }

	}

	}


}

void Error_Display_Handler(void)
{
    static uint8_t error_index = 0;
    static uint32_t start_tick = 0;



    static const ErrorCode_t error_code[] =
    {
        Error_Event_LPSW,
        Error_Event_HPSW,
        Error_Event_ADC,
		Error_Event_OC
    };

    uint8_t checked = 0;

    // Find an active error
    while (checked < 4U)
    {
        if (HMI.Active_Errors & (1U << error_index))
        {
            break;
        }

        error_index++;

        if (error_index >= 4U)
        {
            error_index = 0;
        }

        checked++;
    }

    // No active errors
    if (checked == 4U)
    {
        return;
    }

    // Change displayed error every 2 seconds
    if ((Global_Tick_Count - start_tick) >= 2000U)
    {
        start_tick = Global_Tick_Count;

        error_index++;

        if (error_index >= 4U)
        {
            error_index = 0;
        }

    // Find next active error
        checked = 0;

        while (checked < 4U)
        {
            if (HMI.Active_Errors & (1U << error_index))
            {

                break;
            }

            error_index++;

            if (error_index >= 4U)
            {
                error_index = 0;
            }

            checked++;
        }
    }

    if (error_code[error_index] != Prev_Display_Error_Code)
    {
        switch (error_code[error_index])
        {
            case Error_Event_LPSW:
                LCD_Clear();
                LCD_String_XY(0, 5, "ERROR");
                LCD_String_XY(1, 3, "LPSW_ERROR");
                break;

            case Error_Event_HPSW:
                LCD_Clear();
                LCD_String_XY(0, 5, "ERROR");
                LCD_String_XY(1, 3, "HPSW_ERROR");
                break;

            case Error_Event_ADC:
                LCD_Clear();
                LCD_String_XY(0, 5, "ERROR");
                LCD_String_XY(1, 0, " TEMP_SENS_ERROR");
                break;

            case Error_Event_OC:
                LCD_Clear();
                LCD_String_XY(0, 5, "ERROR");
                LCD_String_XY(1, 4, "OC_ERROR");
                break;

            default:
                break;
        }

        Prev_Display_Error_Code = error_code[error_index];
    }
}

static void update_state_ADC_Error(void ){

					     HMI.Blower_state=Blower_on;
						 Relay_Cntrl(Blower,Blower_on);
						 Led_Cntrl(Blower,Blower_on);
                         Led_Cntrl(Vent,Vent_off);

                     //heater2 off
                     if(HMI.heater2_state!= Heater_off){

                         HMI.heater2_state=Heater_off;
                         Relay_Cntrl(Heater2,Heater_off);

                         }
	                 //heater off
					if(HMI.heater_state!=Heater_off || HMI.user_Heater_state!=Heater_off){
						HMI.heater_state=Heater_off;
						HMI.user_Heater_state=Heater_off;
						Relay_Cntrl(Heater,Heater_off);
						Led_Cntrl(Heater,Heater_off);
									}
				   if((HMI.Active_Errors & ~(1U << ADC_ERROR_INDEX)) == 0U){

	               if(Systick_Tick_Count_ADC_Error>=TICK_COUNT_7MINS&&HMI.Compressor_Error_State==Compressor_on ){
	            	   HMI.Compressor_Error_State=Compressor_off;
	            	   Relay_Cntrl(Compressor,Compressor_off);
	            	   Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
	            	   Led_Cntrl(Compressor,Compressor_off);

	            	   HMI.condenser_state=Condenser_off;
	            	   Relay_Cntrl(Condenser,Condenser_off);
	            	   Led_Cntrl(Condenser,Condenser_off);
	            	 	Systick_Tick_Count_ADC_Error=0;
	            	 	Systick_Tick_Count_Stagger=0;

	             }
	               else if(Systick_Tick_Count_ADC_Error>=TICK_COUNT_3MINS&&HMI.Compressor_Error_State==Compressor_off){

	            	if(Systick_Tick_Count_Stagger>=COMPRESSOR_STAGGER_DELAY_MS){
	            	Relay_Cntrl(Compressor,Compressor_on);
	            	Led_Cntrl(Compressor,Compressor_on);
	            	 HMI.Compressor_Error_State=Compressor_on;

	            	Systick_Tick_Count_ADC_Error=0;

	            	}
	            	else{
	            	Relay_Cntrl(Compressor,Compressor_off);
					Led_Cntrl(Compressor,Compressor_off);
	            	}

                    HMI.condenser_state=Condenser_on;
	            	Relay_Cntrl(Condenser,Condenser_on);
	            	Led_Cntrl(Condenser,Condenser_on);


	             }
	               else{
	            	   if(HMI.Compressor_Error_State==Compressor_off){
	            	   Relay_Cntrl(Compressor,Compressor_off);
	            	   Led_Cntrl(Compressor,Compressor_off);
	            		Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_on);
	            	   HMI.Compressor_Error_State=Compressor_off;
	            	   HMI.condenser_state=Condenser_off;
	            	  Relay_Cntrl(Condenser,Condenser_off);
	            	  Led_Cntrl(Condenser,Condenser_off);
	            	  Systick_Tick_Count_Stagger=0;
	            	   }
	            	   else {
	            	           if(Systick_Tick_Count_Stagger>=TICK_COUNT_10SEC){
	            	               Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
	            	           }
	            	           else{
	            	               Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_on);
	            	           }
	            	       }


	             }
					}
					else{
						 HMI.Compressor_Error_State=Compressor_off;
						 Relay_Cntrl(Compressor,Compressor_off);
						 HMI.condenser_state=Condenser_off;
						 Relay_Cntrl(Condenser,Condenser_off);
						 Led_Cntrl(Condenser,Condenser_off);
						 Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
						 Led_Cntrl(Compressor,Compressor_off);

					}

}
//LPSW and HPSW error should respect heater and should not turn them off if they were on
static void update_state_HPSW_Error(void ){
	               if(HMI.Blower_state!=Blower_on){
					       HMI.Blower_state=Blower_on;
					       Relay_Cntrl(Blower,Blower_on);
					       Led_Cntrl(Blower,Blower_on);
   											}

					 //Vent off
	               if(HMI.vent_state!=Vent_off){
					      HMI.vent_state=Vent_off;
					       Led_Cntrl(Vent,Vent_off);
				}


	 if(HMI.heater2_state== Heater_off){

	                  Relay_Cntrl(Heater2,Heater_off);

	                         }
	 else{

			          Relay_Cntrl(Heater2,Heater_on);

	                         }


	if(HMI.heater_state==Heater_off ){
					HMI.heater_state=Heater_off;
					HMI.user_Heater_state=Heater_off;
					Relay_Cntrl(Heater,Heater_off);
					Led_Cntrl(Heater,Heater_off);
													}
	else{

					HMI.user_Heater_state=Heater_on;
					Relay_Cntrl(Heater,Heater_on);
					Led_Cntrl(Heater,Heater_on);

	}
					//compressor off
	if(HMI.Compressor_Error_State!=Compressor_off || HMI.user_compressor_state!=Compressor_off ||HMI.compressor_state!=Compressor_off){
					HMI.Compressor_Error_State=Compressor_off;
					HMI.user_compressor_state=Compressor_off;
					HMI.compressor_state=Compressor_off;


					Relay_Cntrl(Compressor,Compressor_off);
					//Systick_Tick_Count=0;
					Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
					Led_Cntrl(Compressor,Compressor_off);
					HMI.condenser_state=Condenser_off;
					Relay_Cntrl(Condenser,Condenser_off);
					Led_Cntrl(Condenser,Condenser_off);

	}
	 //solenoid valve off
						Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
						Led_Cntrl(Solenoid_Valve,Solenoid_Valve_off);


}

static void update_state_LPSW_Error(void ){
	if(HMI.Blower_state!=Blower_on){
				    HMI.Blower_state=Blower_on;
				    Relay_Cntrl(Blower,Blower_on);
				    Led_Cntrl(Blower,Blower_on);
									}


					//Vent off
	if(HMI.vent_state!=Vent_off){
					HMI.vent_state=Vent_off;
					//Relay_Cntrl(Vent,Vent_off);
					Led_Cntrl(Vent,Vent_off);
													}

	 if(HMI.heater2_state== Heater_off){

	                  Relay_Cntrl(Heater2,Heater_off);

	                         }
	 else{

			          Relay_Cntrl(Heater2,Heater_on);

	                         }


	if(HMI.heater_state==Heater_off ){
					HMI.heater_state=Heater_off;
					HMI.user_Heater_state=Heater_off;
					Relay_Cntrl(Heater,Heater_off);
					Led_Cntrl(Heater,Heater_off);
													}
	else{

					HMI.user_Heater_state=Heater_on;
					Relay_Cntrl(Heater,Heater_on);
					Led_Cntrl(Heater,Heater_on);

	}
					//compressor off
	if(HMI.Compressor_Error_State!=Compressor_off || HMI.user_compressor_state!=Compressor_off ||HMI.compressor_state!=Compressor_off){
					HMI.Compressor_Error_State=Compressor_off;
					HMI.user_compressor_state=Compressor_off;
					HMI.compressor_state=Compressor_off;
					Relay_Cntrl(Compressor,Compressor_off);
					//Systick_Tick_Count=0;
					Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
					Led_Cntrl(Compressor,Compressor_off);
					HMI.condenser_state=Condenser_off;
					Relay_Cntrl(Condenser,Condenser_off);
					Led_Cntrl(Condenser,Condenser_off);
						                          }
	                //solenoid valve off
					Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
					Led_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

}

static void update_state_OC_Error(void ){
	                    if(HMI.Blower_state!=Blower_on){
						     HMI.Blower_state=Blower_on;
							 Relay_Cntrl(Blower,Blower_on);
							 Led_Cntrl(Blower,Blower_on);
						}

					     //Vent off
						if(HMI.vent_state!=Vent_on){
							HMI.vent_state=Vent_on;
							//Relay_Cntrl(Vent,Vent_off);
							Led_Cntrl(Vent,Vent_on);
										}
	                    //heater2 off
	                   if(HMI.heater2_state!= Heater_off){

	                        HMI.heater2_state=Heater_off;
	                        Relay_Cntrl(Heater2,Heater_off);

	                         }

		                 //heater off
						if(HMI.heater_state!=Heater_off || HMI.user_Heater_state!=Heater_off){
							HMI.heater_state=Heater_off;
							HMI.user_Heater_state=Heater_off;
							Relay_Cntrl(Heater,Heater_off);
							Led_Cntrl(Heater,Heater_off);
										}

	    if(HMI.Compressor_Error_State==Compressor_on ){
	    	 Compressor_Overcurrent_Time_ms=0;
	         HMI.Compressor_Error_State=Compressor_off;

	         OC_Compressor_Tripped=true;
	         //Systick_Tick_Count=0U;
	         Relay_Cntrl(Compressor,Compressor_off);
	         Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
	         Led_Cntrl(Compressor,Compressor_off);
	         //condenser off
	         Relay_Cntrl(Condenser,Condenser_off);
	         Led_Cntrl(Condenser,Condenser_off);
			 Check_Status_Flag=RESET;
		}
	    //solenoid valve off
	   		Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);
	   		Led_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

}
void Backlight_Cntrl(bool On_Off){
if(On_Off){
	PINS_DRV_SetPins(IP_PTE,1U<<PIN_BLC);
}
else{
	PINS_DRV_ClearPins(IP_PTE,1U<<PIN_BLC);
}
}


static void Enter_Preset_Edit_Mode(void){
    HMI.status = AC_off; HMI.compressor_state = Compressor_off;
    HMI.heater_state = Heater_off; HMI.condenser_state = Condenser_off;
    Relay_Cntrl(Compressor,Compressor_off);     Led_Cntrl(Compressor,Compressor_off);
    Relay_Cntrl(Condenser,Condenser_off);       Led_Cntrl(Condenser,Condenser_off);
    Relay_Cntrl(Heater,Heater_off);             Led_Cntrl(Heater,Heater_off);
    Relay_Cntrl(Heater2,Heater_off);             Led_Cntrl(Heater,Heater_off);
    Relay_Cntrl(Solenoid_Valve,Solenoid_Valve_off);

    Edit_Max_Current  = HMI.OC_Current_Val;
    Edit_Wait_Time_Ms = HMI.OC_Time_Val;
    Preset_Edit_Param    = 0U;
    PresetEdit_CompKey_Was_Released = false;
    UI_State = UI_Preset_Edit;
    Preset_Edit_Last_Activity_Tick = Global_Tick_Count;
    Draw_Preset_Edit_Screen();
}


static void Handle_Preset_Edit_Event(HMI_Event_t CurrEvent){
    Preset_Edit_Last_Activity_Tick = Global_Tick_Count;   /* any key = reset 20s idle clock */

    switch(CurrEvent){
        case Event_Increase_Temp:                          /* UP */
            if(Preset_Edit_Param==0U){
            	if(Edit_Max_Current<UPPER_CURRENT_BOUND)  Edit_Max_Current  += MAX_CURRENT_STEP;

            	else                                       Edit_Max_Current=UPPER_CURRENT_BOUND;
            }
            else   {
            	if(Edit_Wait_Time_Ms<UPPER_TIME_BOUND)    Edit_Wait_Time_Ms += WAIT_TIME_STEP_MS;

            	else                                       Edit_Wait_Time_Ms=UPPER_TIME_BOUND;

            }
            break;
        case Event_Decrease_Temp:                           /* DOWN */
            if(Preset_Edit_Param==0U){
            	if(Edit_Max_Current > MAX_CURRENT_STEP)    Edit_Max_Current  -= MAX_CURRENT_STEP;
             }
            else if(Edit_Wait_Time_Ms > WAIT_TIME_STEP_MS) Edit_Wait_Time_Ms -= WAIT_TIME_STEP_MS;
            break;
        case Event_User_Compressor:                          /* OK */
            if(Preset_Edit_Param==0U){ Preset_Edit_Param=1U; }
            else{ Exit_Preset_Edit_Mode(true); return; }
            break;
        default: return;
    }
    Draw_Preset_Edit_Screen();
}

static void Draw_Preset_Edit_Screen(void){
    char buf[17];
    LCD_Clear();
    LCD_String_XY(0,3,Preset_Param_Name[Preset_Edit_Param]);
        if(Preset_Edit_Param==0U){
        	uint32_t current_int = (uint32_t)Edit_Max_Current;
        	uint32_t current_dec = (uint32_t)((Edit_Max_Current - current_int) * 100.0f);
            snprintf(buf,sizeof(buf),"%lu.%02lu Amp", (unsigned long)current_int ,(unsigned long)current_dec );
        } else {
            snprintf(buf,sizeof(buf),"%lu Sec", (unsigned long)(Edit_Wait_Time_Ms/1000U));
        }
        LCD_String_XY(1,3,buf);
}

static void Exit_Preset_Edit_Mode(bool Save){
    if(Save){
        HMI.OC_Current_Val     = Edit_Max_Current;
        HMI.OC_Time_Val        = Edit_Wait_Time_Ms;
        EEPROM.oc_current_x100 = Amps_To_Fixed(HMI.OC_Current_Val);
        EEPROM.oc_time_ms      = Millis_To_Fixed(HMI.OC_Time_Val);
        (void)EEPROM_Write(&EEPROM);   // one-time factory value -> commit now
    }
    UI_State = UI_Normal;

    HMI.status      = AC_on;
    EEPROM.ac_state = (uint8_t)HMI.status;
    Backlight_Cntrl(ON);
    Prev_Display_State=-1;
    LCD_Clear();
    Compressor_Min_On_Time_Tick_Count=0;
   	Compressor_Min_On_Time_Flag=RESET ;

}

void Process_Preset_Edit_Mode(void){
    if(UI_State != UI_Preset_Edit) return;
    if((Global_Tick_Count - Preset_Edit_Last_Activity_Tick) >= PRESET_EDIT_IDLE_MS){
        Exit_Preset_Edit_Mode(false);   // timeout -> discard, don't silently commit a half-set value
    }
}

static void Enter_Curr_View_Mode(void){
    Curr_View_Start_Tick = Global_Tick_Count;
    UI_State = UI_Show_Current;
    CurrView_Src_Was_Released = false;   /* key is still down from opening it - arm only after it's let go */
    LCD_Clear();
    Draw_Curr_View_Screen();
}

static void Draw_Curr_View_Screen(void){
    char buf[17];

    if(Curr_View_Source == CURR_VIEW_COMPRESSOR){
        float    comp_a     = ADC_Volts_To_Amps(ADC_Data.ADC_Compressor_Val,Compressor);
        float    cond_a     = ADC_Volts_To_Amps(ADC_Data.ADC_Condenser_Val, Condenser);
        uint16_t comp_x100  = (uint16_t)(comp_a * 100.0f);
        uint16_t cond_x100  = (uint16_t)(cond_a * 100.0f);

        snprintf(buf, sizeof(buf), "COMP  %u.%02u A  ", comp_x100/100U, comp_x100%100U);
        LCD_String_XY(0, 0, buf);
        snprintf(buf, sizeof(buf), "COND  %u.%02u A  ", cond_x100/100U, cond_x100%100U);
        LCD_String_XY(1, 0, buf);
    }
    else{ // CURR_VIEW_BLOWER
        float    blow_a    = ADC_Volts_To_Amps(ADC_Data.ADC_Blower_Val, Blower);
        uint16_t blow_x100 = (uint16_t)(blow_a * 100.0f);

        LCD_String_XY(0, 0, "BLOWER CURRENT  ");
        snprintf(buf, sizeof(buf), "%u.%02u A", blow_x100/100U, blow_x100%100U);
        LCD_String_XY(1, 0, buf);
    }
}

static void Exit_Curr_View_Mode(void){
    UI_State = UI_Normal;

    Prev_Display_State = -1;
    Prev_Mode           = -1;
    Prev_Set_Temp        = -1;
    Prev_Curr_Temp       = -1;
    LCD_Clear();
}


void Process_Curr_View_Mode(void){
    static uint32_t Last_Refresh_Tick = 0U;

    if(UI_State != UI_Show_Current) return;
    if(HMI.error_flag == error_flag_set){
           Exit_Curr_View_Mode();    // let the error screen take over immediately
           return;
       }
    if((Global_Tick_Count - Curr_View_Start_Tick) >= CURR_VIEW_WINDOW_MS){
        Exit_Curr_View_Mode();
        return;
    }
    if((Global_Tick_Count - Last_Refresh_Tick) >= CURR_VIEW_REFRESH_MS){
        Last_Refresh_Tick = Global_Tick_Count;
        Draw_Curr_View_Screen();   // keep the reading live while the screen is up
    }
}
