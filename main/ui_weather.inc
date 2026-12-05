/* Native, scalable weather graphics. All rendering stays on the LVGL task. */
static lv_obj_t *s_controls_page, *s_weather_page, *s_weather_status, *s_forecast_status;
static lv_obj_t *s_weather_heading, *s_weather_summary, *s_weather_fields[WEATHER_MAX_FIELDS];
static lv_obj_t *s_page_indicator, *s_header_hit, *s_wake_shield;
static lv_obj_t *s_weather_sections[3], *s_weather_tabs[3], *s_weather_modal;
static lv_obj_t *s_feels, *s_dew, *s_humidity, *s_wind, *s_gust, *s_wind_dir;
static lv_obj_t *s_pressure, *s_rain_day, *s_rain_rate, *s_uv, *s_solar, *s_sun, *s_risk, *s_tomorrow;
static lv_obj_t *s_chart_caption, *s_chart_times[4];
static lv_obj_t *s_risk_card, *s_risk_title, *s_risk_pill, *s_risk_label;
static lv_obj_t *s_hero_icon, *s_compass, *s_hour_chart, *s_forecast_cards[WEATHER_DAYS];
static weather_snapshot_t *s_weather_view;
static uint32_t s_weather_revision=UINT32_MAX;
static bool s_show_weather;
static unsigned s_weather_section;
static display_policy_t s_display_policy;
static int s_last_backlight=-1;

/* Keep labels and their scrolling animations stable between real changes. */
static void weather_set_text(lv_obj_t *label,const char *text)
{
    if(strcmp(lv_label_get_text(label),text))lv_label_set_text(label,text);
}
static lv_obj_t *s_day_dates[WEATHER_DAYS],*s_day_icons[WEATHER_DAYS];
static lv_obj_t *s_day_highs[WEATHER_DAYS],*s_day_lows[WEATHER_DAYS],*s_day_rains[WEATHER_DAYS],*s_day_bars[WEATHER_DAYS];
static weather_hour_t s_drawn_hours[WEATHER_HOURS];
static unsigned s_drawn_hour_count;
static float s_drawn_direction=NAN;
static void weather_set_icon(lv_obj_t *obj,weather_icon_t icon)
{
    if((weather_icon_t)(uintptr_t)lv_obj_get_user_data(obj)==icon)return;
    lv_obj_set_user_data(obj,(void *)(uintptr_t)icon);lv_obj_invalidate(obj);
}
static lv_obj_t *weather_text(lv_obj_t *parent,const char *value,int x,int y,int width,const lv_font_t *font,uint32_t color)
{
    lv_obj_t *label=make_label(parent,value,x,y,font,color);
    lv_obj_set_width(label,width);lv_label_set_long_mode(label,LV_LABEL_LONG_MODE_DOTS);return label;
}
static lv_obj_t *weather_container(lv_obj_t *parent,int x,int y,int width,int height)
{
    lv_obj_t *o=lv_obj_create(parent);lv_obj_remove_style_all(o);
    lv_obj_set_pos(o,x,y);lv_obj_set_size(o,width,height);
    lv_obj_remove_flag(o,LV_OBJ_FLAG_SCROLLABLE|LV_OBJ_FLAG_CLICKABLE);return o;
}
static void set_page(bool weather)
{
    s_show_weather=weather&&settings_get()->weather_enabled;
    if(s_show_weather){lv_obj_add_flag(s_controls_page,LV_OBJ_FLAG_HIDDEN);lv_obj_remove_flag(s_weather_page,LV_OBJ_FLAG_HIDDEN);}
    else{lv_obj_remove_flag(s_controls_page,LV_OBJ_FLAG_HIDDEN);if(s_weather_page)lv_obj_add_flag(s_weather_page,LV_OBJ_FLAG_HIDDEN);}
    if(s_page_indicator)weather_set_text(s_page_indicator,s_show_weather?"Weather":"Controls");
}
static void header_navigation_cb(lv_event_t *e)
{
    if(lv_event_get_code(e)==LV_EVENT_GESTURE){
        lv_indev_t *input=lv_indev_active();lv_dir_t dir=input?lv_indev_get_gesture_dir(input):LV_DIR_NONE;
        if(dir==LV_DIR_LEFT||dir==LV_DIR_RIGHT){set_page(!s_show_weather);lv_indev_wait_release(input);}
    }else if(lv_event_get_code(e)==LV_EVENT_SHORT_CLICKED)set_page(!s_show_weather);
}
static void wake_cb(lv_event_t *e)
{
    display_policy_touch(&s_display_policy,settings_get(),esp_timer_get_time());
    if(lv_event_get_code(e)==LV_EVENT_RELEASED)lv_obj_add_flag(s_wake_shield,LV_OBJ_FLAG_HIDDEN);
}
static void wx_line(lv_layer_t *layer,int x1,int y1,int x2,int y2,int width,uint32_t color,lv_opa_t opacity)
{
    lv_draw_line_dsc_t d;lv_draw_line_dsc_init(&d);d.p1=(lv_point_precise_t){x1,y1};d.p2=(lv_point_precise_t){x2,y2};
    d.width=width;d.color=c(color);d.opa=opacity;d.round_start=d.round_end=1;lv_draw_line(layer,&d);
}
static void wx_disc(lv_layer_t *layer,int x,int y,int width,int height,uint32_t color,lv_opa_t opacity)
{
    lv_draw_rect_dsc_t d;lv_draw_rect_dsc_init(&d);d.radius=LV_RADIUS_CIRCLE;d.bg_color=c(color);d.bg_opa=opacity;
    lv_area_t area={x,y,x+width-1,y+height-1};lv_draw_rect(layer,&d,&area);
}
static void wx_triangle(lv_layer_t *layer,int x1,int y1,int x2,int y2,int x3,int y3,uint32_t color)
{
    lv_draw_triangle_dsc_t d;lv_draw_triangle_dsc_init(&d);
    d.p[0]=(lv_point_precise_t){x1,y1};d.p[1]=(lv_point_precise_t){x2,y2};d.p[2]=(lv_point_precise_t){x3,y3};d.color=c(color);d.opa=LV_OPA_COVER;lv_draw_triangle(layer,&d);
}
/* Icon coordinates are on a 100 x 100 grid, scaled to the widget. Theme
 * palettes, soft halos and crisp outlines stay consistent at either size. */
static void icon_draw(lv_event_t *e)
{
    lv_obj_t *obj=lv_event_get_target(e);lv_area_t a;lv_obj_get_coords(obj,&a);lv_layer_t *layer=lv_event_get_layer(e);
    int size=lv_obj_get_width(obj);weather_icon_t icon=(weather_icon_t)(uintptr_t)lv_obj_get_user_data(obj);
#define X(v) (a.x1+(v)*size/100)
#define Y(v) (a.y1+(v)*size/100)
#define S(v) ((v)*size/100)
    if(icon==WX_UNKNOWN){wx_disc(layer,X(31),Y(31),S(38),S(38),T->muted,50);return;}
    bool sun=icon==WX_CLEAR||icon==WX_PARTLY;
    if(sun){
        int cx=icon==WX_CLEAR?50:66,cy=icon==WX_CLEAR?45:31;
        wx_disc(layer,X(cx-31),Y(cy-31),S(62),S(62),T->warm,24);
        for(int i=0;i<8;i++){float angle=(float)i*0.785398f;wx_line(layer,X(cx+(int)(cosf(angle)*25)),Y(cy+(int)(sinf(angle)*25)),X(cx+(int)(cosf(angle)*32)),Y(cy+(int)(sinf(angle)*32)),S(3)+1,T->warm,230);}
        wx_disc(layer,X(cx-18),Y(cy-18),S(36),S(36),T->warm,255);
        wx_disc(layer,X(cx-12),Y(cy-14),S(15),S(12),T->text,90);
    }
    if(icon==WX_WIND){
        for(int i=0;i<3;i++){int y=32+i*17;wx_line(layer,X(12+i*8),Y(y),X(75-i*8),Y(y),S(4)+1,T->accent,230);wx_disc(layer,X(70-i*8),Y(y-10),S(19),S(14),T->muted,180);}return;
    }
    if(icon!=WX_CLEAR){
        uint32_t cloud=icon==WX_STORM?T->muted:T->text;
        wx_disc(layer,X(10),Y(42),S(38),S(29),cloud,255);
        wx_disc(layer,X(27),Y(24),S(48),S(45),cloud,255);
        wx_disc(layer,X(58),Y(41),S(31),S(30),cloud,255);
        wx_disc(layer,X(20),Y(51),S(60),S(22),cloud,255);
        wx_disc(layer,X(34),Y(30),S(23),S(15),T->accent_2,45);
    }
    if(icon==WX_RAIN||icon==WX_STORM)for(int i=0;i<3;i++)wx_line(layer,X(31+i*19),Y(80),X(27+i*19),Y(91),S(4)+1,T->accent,255);
    if(icon==WX_STORM){wx_triangle(layer,X(55),Y(57),X(43),Y(81),X(63),Y(74),T->warm);wx_triangle(layer,X(63),Y(72),X(51),Y(96),X(52),Y(75),T->warm);}
    if(icon==WX_SNOW)for(int i=0;i<3;i++){int x=27+i*24;wx_line(layer,X(x-4),Y(83),X(x+4),Y(91),2,T->accent,255);wx_line(layer,X(x+4),Y(83),X(x-4),Y(91),2,T->accent,255);}
    if(icon==WX_FOG)for(int i=0;i<3;i++)wx_line(layer,X(16+i*6),Y(74+i*9),X(86-i*6),Y(74+i*9),S(3)+1,T->muted,210);
#undef X
#undef Y
#undef S
}
static lv_obj_t *weather_icon(lv_obj_t *parent,int x,int y,int size,weather_icon_t kind)
{
    lv_obj_t *o=weather_container(parent,x,y,size,size);lv_obj_set_user_data(o,(void *)(uintptr_t)kind);
    lv_obj_add_event_cb(o,icon_draw,LV_EVENT_DRAW_MAIN,NULL);return o;
}
static void compass_draw(lv_event_t *e)
{
    lv_obj_t *o=lv_event_get_target(e);lv_area_t a;lv_obj_get_coords(o,&a);lv_layer_t *layer=lv_event_get_layer(e);
    int cx=(a.x1+a.x2)/2,cy=(a.y1+a.y2)/2;
    /* Soft bezel and shaded face, with a single raised directional arrow. */
    wx_disc(layer,cx-41,cy-39,84,84,0x000000,55);
    wx_disc(layer,cx-42,cy-42,84,84,T->card_border,220);
    lv_draw_rect_dsc_t face;lv_draw_rect_dsc_init(&face);face.radius=LV_RADIUS_CIRCLE;
    face.bg_color=c(T->card_bg_2);face.bg_opa=LV_OPA_COVER;
    face.bg_grad.dir=LV_GRAD_DIR_VER;face.bg_grad.stops_count=2;
    face.bg_grad.stops[0].color=lv_color_mix(c(T->accent),c(T->card_bg_2),65);face.bg_grad.stops[0].opa=255;face.bg_grad.stops[0].frac=0;
    face.bg_grad.stops[1].color=c(T->card_bg);face.bg_grad.stops[1].opa=255;face.bg_grad.stops[1].frac=255;
    lv_area_t circle={cx-39,cy-39,cx+39,cy+39};lv_draw_rect(layer,&face,&circle);
    for(int i=0;i<4;i++){float angle=i*1.5707963f;wx_disc(layer,cx+(int)(sinf(angle)*34)-1,cy-(int)(cosf(angle)*34)-1,3,3,T->muted,140);}
    float direction=s_weather_view->current.direction;
    if(isfinite(direction)){
        float angle=direction*0.017453293f,dx=sinf(angle),dy=-cosf(angle);
        for(int pass=0;pass<2;pass++){
            int offset=pass?0:2;uint32_t color=pass?T->accent:0x000000;
            int x=cx+offset,y=cy+offset;
            wx_line(layer,x-(int)(dx*20),y-(int)(dy*20),x+(int)(dx*12),y+(int)(dy*12),pass?9:12,color,pass?255:65);
            wx_triangle(layer,x+(int)(dx*30),y+(int)(dy*30),x+(int)(dx*7+dy*14),y+(int)(dy*7-dx*14),x+(int)(dx*7-dy*14),y+(int)(dy*7+dx*14),color);
        }
        wx_line(layer,cx-(int)(dx*18)+1,cy-(int)(dy*18)-1,cx+(int)(dx*12)+1,cy+(int)(dy*12)-1,2,T->text,150);
        wx_line(layer,cx+(int)(dx*26),cy+(int)(dy*26),cx+(int)(dx*8+dy*10),cy+(int)(dy*8-dx*10),2,T->text,130);
    }
}
/* Match HeatIndexDisplay's 7C warning palette and risk labels. Its cold
 * palette bands and warning-label bands are intentionally independent. */
typedef struct {
    const char *label;
    uint32_t top,bottom,border,status,accent;
} weather_risk_style_t;
static weather_risk_style_t weather_risk_style(float fahrenheit,bool cold)
{
    if(!isfinite(fahrenheit))return (weather_risk_style_t){"UNAVAILABLE",T->card_bg_2,T->card_bg,T->card_border,T->card_bg,T->muted};
    if(cold){
        const char *label=fahrenheit<=-35?"EXTREME DANGER":fahrenheit<=-20?"DANGER":fahrenheit<=0?"VERY COLD":fahrenheit<=20?"COLD":"CHILLY";
        if(fahrenheit<=-48)return (weather_risk_style_t){label,0x6c3aa8,0x1f0f43,0xbe84f2,0x27124f,0xdbacff};
        if(fahrenheit<=-32)return (weather_risk_style_t){label,0x2569b8,0x0a224e,0x63abff,0x091e43,0x8bc6ff};
        if(fahrenheit<=-18)return (weather_risk_style_t){label,0x4ea6da,0x0d3d60,0x9edfff,0x0b304c,0xc2ebff};
        return (weather_risk_style_t){label,0x124f86,0x06192c,0x58b7ff,0x081c31,0x7bc9ff};
    }
    if(fahrenheit>=125)return (weather_risk_style_t){"EXTREME DANGER",0xb21585,0x37082f,0xf457cc,0x4c0a40,0xff8be4};
    if(fahrenheit>=103)return (weather_risk_style_t){"DANGER",0xd83b35,0x46110f,0xff7168,0x52120e,0xff8c82};
    if(fahrenheit>=90)return (weather_risk_style_t){"EXTREME CAUTION",0xdd751d,0x471e08,0xffad4b,0x582307,0xffc06e};
    if(fahrenheit>=80)return (weather_risk_style_t){"CAUTION",0xc59b17,0x423207,0xffe45e,0x5b4407,0xffeb80};
    return (weather_risk_style_t){"NORMAL",0x287a45,0x0a2314,0x61d889,0x123a20,0x8fe8aa};
}
static bool weather_wind_chill_applies(const weather_current_t *current)
{
    return isfinite(current->temp)&&isfinite(current->wind)&&current->temp<=10&&current->wind>3.0f*1.609344f;
}
static void update_weather_risk(const weather_current_t *current)
{
    bool cold=weather_wind_chill_applies(current);
    float value=cold?current->wind_chill:current->heat_index;
    weather_risk_style_t risk=weather_risk_style(value*1.8f+32,cold);
    weather_set_text(s_risk_title,cold?"WIND CHILL":"HEAT INDEX");
    char text[48];weather_format(text,sizeof(text),value,"temp",settings_get()->weather_units);
    weather_set_text(s_risk,text);weather_set_text(s_risk_label,risk.label);
    /* Avoid style invalidation on otherwise identical station refreshes. */
    if(lv_color_to_u32(lv_obj_get_style_bg_color(s_risk_card,0))!=lv_color_to_u32(c(risk.top))){
        lv_obj_set_style_bg_color(s_risk_card,c(risk.top),0);
        lv_obj_set_style_bg_grad_color(s_risk_card,c(risk.bottom),0);
        lv_obj_set_style_border_color(s_risk_card,c(risk.border),0);
        lv_obj_set_style_bg_color(s_risk_pill,c(risk.status),0);
        lv_obj_set_style_border_color(s_risk_pill,c(risk.accent),0);
        lv_obj_set_style_text_color(s_risk_label,c(risk.accent),0);
    }
}
static void chart_draw(lv_event_t *e)
{
    lv_obj_t *o=lv_event_get_target(e);lv_area_t a;lv_obj_get_coords(o,&a);lv_layer_t *layer=lv_event_get_layer(e);
    weather_snapshot_t *w=s_weather_view;int width=lv_obj_get_width(o),height=lv_obj_get_height(o);
    for(int i=0;i<3;i++)wx_line(layer,a.x1,a.y1+i*(height-1)/2,a.x2,a.y1+i*(height-1)/2,1,T->card_border,100);
    float low=INFINITY,high=-INFINITY;
    for(unsigned i=0;i<w->hour_count;i++){float v=w->hours[i].temp;if(isfinite(v)){low=fminf(low,v);high=fmaxf(high,v);}}
    if(!isfinite(low)||w->hour_count<2)return;
    if(high-low<2){high+=1;low-=1;}
    bool previous=false;int px=0,py=0;
    for(unsigned i=0;i<w->hour_count;i++){
        int x=a.x1+26+(int)i*(width-52)/(w->hour_count-1);float chance=w->hours[i].rain_chance;
        if(isfinite(chance)){int bar=(int)(chance*(height-12)/100);wx_disc(layer,x-6,a.y2-bar,12,bar+1,T->accent_2,95);}
        float temp=w->hours[i].temp;
        if(isfinite(temp)){
            int y=a.y2-6-(int)((temp-low)/(high-low)*(height-28));
            if(previous){wx_line(layer,px,py,x,y,7,T->accent,30);wx_line(layer,px,py,x,y,3,T->accent,255);}
            wx_disc(layer,x-3,y-3,6,6,T->text,255);px=x;py=y;previous=true;
        }else previous=false;
    }
    for(unsigned i=0;i<w->hour_count;i++){
        float temp=w->hours[i].temp;if(!isfinite(temp))continue;
        int x=a.x1+26+(int)i*(width-52)/(w->hour_count-1);
        int y=a.y2-6-(int)((temp-low)/(high-low)*(height-28));
        char text[16];snprintf(text,sizeof(text),"%.0f°",settings_get()->weather_units?temp:temp*1.8f+32);
        lv_draw_label_dsc_t label;lv_draw_label_dsc_init(&label);
        label.text=text;label.text_local=1;label.font=&lv_font_montserrat_14;label.color=c(T->text);
        label.align=LV_TEXT_ALIGN_CENTER;
        lv_area_t area={x-26,y-21,x+25,y-5};lv_draw_label(layer,&label,&area);
    }
}
static void weather_section(unsigned section)
{
    s_weather_section=section;
    for(unsigned i=0;i<3;i++){
        if(i==section){lv_obj_remove_flag(s_weather_sections[i],LV_OBJ_FLAG_HIDDEN);lv_obj_set_style_bg_color(s_weather_tabs[i],c(T->accent),0);lv_obj_set_style_text_color(s_weather_tabs[i],c(T->screen_bg),0);}
        else{lv_obj_add_flag(s_weather_sections[i],LV_OBJ_FLAG_HIDDEN);lv_obj_set_style_bg_color(s_weather_tabs[i],c(T->card_bg),0);lv_obj_set_style_text_color(s_weather_tabs[i],c(T->muted),0);}
    }
}
static void weather_tab_cb(lv_event_t *e){weather_section((unsigned)(uintptr_t)lv_event_get_user_data(e));}
static void close_weather_modal(lv_event_t *e){(void)e;if(s_weather_modal){lv_obj_delete(s_weather_modal);s_weather_modal=NULL;}}
static void weather_clock(char *out,size_t size,time_t stamp)
{
    if(!stamp){snprintf(out,size,"--");return;}
    struct tm local;localtime_r(&stamp,&local);
    snprintf(out,size,"%d:%02d %s",local.tm_hour%12?local.tm_hour%12:12,local.tm_min,local.tm_hour<12?"am":"pm");
}
static void show_day(lv_event_t *e)
{
    unsigned index=(unsigned)(uintptr_t)lv_event_get_user_data(e);if(index>=s_weather_view->day_count)return;
    close_weather_modal(NULL);weather_day_t *day=&s_weather_view->days[index];bool metric=settings_get()->weather_units;
    s_weather_modal=make_card(s_weather_page,86,118,628,334);
    lv_obj_set_style_bg_opa(s_weather_modal,LV_OPA_COVER,0);
    char date[80];struct tm tm;localtime_r(&day->date,&tm);strftime(date,sizeof(date),"%A, %B %d",&tm);
    weather_text(s_weather_modal,date,22,18,520,&lv_font_montserrat_22,T->text);
    lv_obj_t *close=lv_button_create(s_weather_modal);lv_obj_set_pos(close,564,10);lv_obj_set_size(close,48,40);
    lv_obj_set_style_bg_color(close,c(T->card_bg_2),0);lv_obj_t *label=lv_label_create(close);weather_set_text(label,LV_SYMBOL_CLOSE);lv_obj_center(label);lv_obj_add_event_cb(close,close_weather_modal,LV_EVENT_CLICKED,NULL);
    weather_icon(s_weather_modal,24,62,124,day->icon);
    weather_text(s_weather_modal,weather_icon_name(day->icon),169,61,420,&lv_font_montserrat_22,T->text);
    char hi[40],lo[40],line[160];weather_format(hi,sizeof(hi),day->high,"temp",metric);weather_format(lo,sizeof(lo),day->low,"temp",metric);
    snprintf(line,sizeof(line),"High %s   /   Low %s",hi,lo);weather_text(s_weather_modal,line,169,96,430,&lv_font_montserrat_18,T->warm);
    weather_format(hi,sizeof(hi),day->rain,"rain",metric);weather_format(lo,sizeof(lo),day->rain_chance,"percent",metric);
    snprintf(line,sizeof(line),"Rain %s  |  Chance %s",hi,lo);weather_text(s_weather_modal,line,169,128,430,&lv_font_montserrat_16,T->muted);
    weather_format(hi,sizeof(hi),day->wind,"wind",metric);weather_format(lo,sizeof(lo),day->uv,"",metric);
    snprintf(line,sizeof(line),"Wind %s  |  UV %s",hi,lo);weather_text(s_weather_modal,line,169,156,430,&lv_font_montserrat_16,T->muted);
    weather_clock(hi,sizeof(hi),day->sunrise);
    weather_clock(lo,sizeof(lo),day->sunset);
    snprintf(line,sizeof(line),"Sunrise %s   /   Sunset %s",hi,lo);weather_text(s_weather_modal,line,22,207,580,&lv_font_montserrat_16,T->accent);
    const char *narrative=day->narrative[0]?day->narrative:"Forecast values are model guidance for the station location. Actual local conditions may differ.";
    label=weather_text(s_weather_modal,narrative,22,245,580,&lv_font_montserrat_16,T->muted);lv_label_set_long_mode(label,LV_LABEL_LONG_MODE_WRAP);lv_obj_set_height(label,70);
}
static void formatted(lv_obj_t *label,float value,const char *kind){char text[64];weather_format(text,sizeof(text),value,kind,settings_get()->weather_units);weather_set_text(label,text);}
static void update_weather_view(void)
{
    if(!s_weather_view||!weather_copy(s_weather_view))return;
    weather_snapshot_t *w=s_weather_view;int64_t now=esp_timer_get_time();time_t wall=time(NULL);
    char status[224];unsigned age=w->observed_at&&wall>w->observed_at?(unsigned)(wall-w->observed_at):0;
    bool stale=w->observed_at&&(age>900||now-w->station_received_us>(int64_t)(settings_get()->weather_poll_minutes+2)*60000000);
    const char *provider=settings_get()->weather_provider?"Ambient Weather":"Weather Underground";
    if(w->station_status[0])snprintf(status,sizeof(status),"%s | %s%s",provider,w->observed_at?"Cached - ":"",w->station_status);
    else if(w->observed_at)snprintf(status,sizeof(status),"%s | %sObserved %u min ago%s",provider,stale?"Stale - ":"",age/60,w->truncated?" | First 48 readings":"");
    else snprintf(status,sizeof(status),"%s | Waiting for station",provider);
    weather_set_text(s_weather_status,status);
    unsigned forecast_age=w->forecast_received_us?(unsigned)((now-w->forecast_received_us)/60000000):0;
    const char *forecast=settings_get()->weather_forecast==1?"Weather Underground":"Open-Meteo";
    if(w->forecast_status[0])snprintf(status,sizeof(status),"%s forecast | %s%s",forecast,w->day_count?"Cached - ":"",w->forecast_status);
    else if(w->forecast_received_us)snprintf(status,sizeof(status),"%s forecast | %s%u min ago",forecast,forecast_age>30?"Stale - ":"Updated ",forecast_age);
    else snprintf(status,sizeof(status),"Forecast waiting for station coordinates");
    weather_set_text(s_forecast_status,status);
    if(w->revision==s_weather_revision)return;
    s_weather_revision=w->revision;
    weather_set_text(s_weather_heading,w->name[0]?w->name:"Your weather station");
    formatted(s_weather_summary,w->current.temp,"temp");
    /* Keep extreme temperatures readable without dropping digits or units. */
    lv_point_t temperature_size;
    lv_text_get_size(&temperature_size,lv_label_get_text(s_weather_summary),&font_outfit_semibold_48,0,0,LV_COORD_MAX,LV_TEXT_FLAG_NONE);
    const lv_font_t *temperature_font=temperature_size.x>194?&lv_font_montserrat_36:&font_outfit_semibold_48;
    if(lv_obj_get_style_text_font(s_weather_summary,0)!=temperature_font)lv_obj_set_style_text_font(s_weather_summary,temperature_font,0);
    char value[64];weather_format(value,sizeof(value),w->current.feels,"temp",settings_get()->weather_units);snprintf(status,sizeof(status),"Feels like %s",value);weather_set_text(s_feels,status);
    weather_format(value,sizeof(value),w->current.dew,"temp",settings_get()->weather_units);snprintf(status,sizeof(status),"Dew point  %s",value);weather_set_text(s_dew,status);
    weather_format(value,sizeof(value),w->current.humidity,"percent",true);snprintf(status,sizeof(status),"Humidity   %s",value);weather_set_text(s_humidity,status);
    formatted(s_wind,w->current.wind,"wind");weather_format(value,sizeof(value),w->current.gust,"wind",settings_get()->weather_units);snprintf(status,sizeof(status),"Gust %s",value);weather_set_text(s_gust,status);
    static const char *dirs[]={"N","NNE","NE","ENE","E","ESE","SE","SSE","S","SSW","SW","WSW","W","WNW","NW","NNW"};
    if(isfinite(w->current.direction))snprintf(status,sizeof(status),"From %s  %.0f°",dirs[(int)lroundf(w->current.direction/22.5f)%16],w->current.direction);else snprintf(status,sizeof(status),"Direction unavailable");weather_set_text(s_wind_dir,status);
    if((isfinite(w->current.direction)!=isfinite(s_drawn_direction)) || (isfinite(w->current.direction)&&w->current.direction!=s_drawn_direction)){
        s_drawn_direction=w->current.direction;lv_obj_invalidate(s_compass);
    }
    formatted(s_pressure,w->current.pressure,"pressure");formatted(s_rain_day,w->current.rain_day,"rain");formatted(s_rain_rate,w->current.rain_rate,"rate");
    weather_format(value,sizeof(value),w->current.uv,"",true);snprintf(status,sizeof(status),"UV %s",value);weather_set_text(s_uv,status);
    formatted(s_solar,w->current.solar,"W/m2");update_weather_risk(&w->current);
    weather_icon_t today=w->day_count?w->days[0].icon:WX_UNKNOWN;
    weather_set_icon(s_hero_icon,today);
    char rise[20]="--",set[20]="--";struct tm tm;
    weather_clock(rise,sizeof(rise),w->day_count?w->days[0].sunrise:0);
    weather_clock(set,sizeof(set),w->day_count?w->days[0].sunset:0);
    snprintf(status,sizeof(status),"%s\n%s",rise,set);weather_set_text(s_sun,status);
    char lo[48],hi[48];weather_format(hi,sizeof(hi),w->day_count>1?w->days[1].high:NAN,"temp",settings_get()->weather_units);weather_format(lo,sizeof(lo),w->day_count>1?w->days[1].low:NAN,"temp",settings_get()->weather_units);
    snprintf(status,sizeof(status),"High %s\nLow %s",hi,lo);weather_set_text(s_tomorrow,status);
    for(unsigned i=0;i<WEATHER_MAX_FIELDS;i++){
        lv_obj_t *cell=s_weather_fields[i];if(i>=w->field_count){lv_obj_add_flag(cell,LV_OBJ_FLAG_HIDDEN);continue;}
        lv_obj_remove_flag(cell,LV_OBJ_FLAG_HIDDEN);weather_set_text(lv_obj_get_child(cell,0),w->fields[i].label);
        snprintf(status,sizeof(status),"%s %s",w->fields[i].value,w->fields[i].unit);weather_set_text(lv_obj_get_child(cell,1),status);
    }
    for(unsigned i=0;i<WEATHER_DAYS;i++){
        const weather_day_t *day=i<w->day_count?&w->days[i]:NULL;
        if(day){localtime_r(&day->date,&tm);strftime(value,sizeof(value),"%a %m/%d",&tm);}else snprintf(value,sizeof(value),"Waiting");
        weather_set_text(s_day_dates[i],value);weather_set_icon(s_day_icons[i],day?day->icon:WX_UNKNOWN);
        weather_format(hi,sizeof(hi),day?day->high:NAN,"temp",settings_get()->weather_units);
        weather_format(lo,sizeof(lo),day?day->low:NAN,"temp",settings_get()->weather_units);
        weather_set_text(s_day_highs[i],hi);snprintf(status,sizeof(status),"Low %s",lo);weather_set_text(s_day_lows[i],status);
        weather_format(value,sizeof(value),day?day->rain_chance:NAN,"percent",true);
        snprintf(status,sizeof(status),"%s rain",value);weather_set_text(s_day_rains[i],status);
        int bar_width=day&&isfinite(day->rain_chance)?(int)(day->rain_chance*1.1f):0;
        if(lv_obj_get_width(s_day_bars[i])!=bar_width)lv_obj_set_width(s_day_bars[i],bar_width);
    }
    if(w->hour_count){
        float min=INFINITY,max=-INFINITY;
        for(unsigned i=0;i<w->hour_count;i++)if(isfinite(w->hours[i].temp)){min=fminf(min,w->hours[i].temp);max=fmaxf(max,w->hours[i].temp);}
        weather_format(lo,sizeof(lo),min,"temp",settings_get()->weather_units);weather_format(hi,sizeof(hi),max,"temp",settings_get()->weather_units);
        snprintf(status,sizeof(status),"NEXT %u HOURS  |  %s to %s  |  Line: temperature / bars: rain chance",w->hour_count,lo,hi);
        weather_set_text(s_chart_caption,status);
        for(unsigned i=0;i<4;i++){unsigned index=i*(w->hour_count-1)/3;localtime_r(&w->hours[index].time,&tm);strftime(value,sizeof(value),"%H:%M",&tm);weather_set_text(s_chart_times[i],value);}
    }else{
        weather_set_text(s_chart_caption,settings_get()->weather_forecast==1?"DAILY OUTLOOK BELOW  |  Hourly chart requires Open-Meteo":"Hourly forecast is not available yet");
        for(unsigned i=0;i<4;i++)weather_set_text(s_chart_times[i],"--");
    }
    if(s_drawn_hour_count!=w->hour_count||memcmp(s_drawn_hours,w->hours,w->hour_count*sizeof(*w->hours))){
        memcpy(s_drawn_hours,w->hours,w->hour_count*sizeof(*w->hours));s_drawn_hour_count=w->hour_count;
        lv_obj_invalidate(s_hour_chart);
    }
}
static bool pointer_pressed(void)
{
    for (lv_indev_t *dev = lv_indev_get_next(NULL); dev; dev = lv_indev_get_next(dev)) {
        if (lv_indev_get_type(dev) == LV_INDEV_TYPE_POINTER &&
            lv_indev_get_state(dev) == LV_INDEV_STATE_PRESSED) return true;
    }
    return false;
}
/* The only backlight controller: brightness, vacancy sleep and wake. */
static void display_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    const panel_settings_t *cfg = settings_get();
    int64_t now = esp_timer_get_time();
    /* Recent input, or a finger held down, extends the wake hold. */
    if (!s_display_policy.asleep && (lv_display_get_inactive_time(s_disp) < 300 || pointer_pressed()))
        display_policy_touch(&s_display_policy, cfg, now);
    presence_reading_t presence = c4001_reading();
    ambient_light_reading_t light = sensors_ambient_light();
    /* Missing or stale readings never count as a vacant room or a lux value. */
    bool presence_valid = cfg->presence_enabled && presence.available && presence.sampled_us > 0 &&
        now >= presence.sampled_us && now - presence.sampled_us < 3000000;
    bool light_valid = cfg->ambient_light_enabled && light.available && light.sampled_us > 0 &&
        now >= light.sampled_us &&
        now - light.sampled_us < ((int64_t)cfg->sensor_interval_seconds * 3 + 5) * 1000000;
    /* Touch-only hours need local time; until the clock is set, -1 keeps the
     * normal presence/sleep behavior. */
    int local_minute = -1;
    time_t wall = time(NULL);
    struct tm local;
    if (wall >= 1704067200 && localtime_r(&wall, &local)) local_minute = local.tm_hour * 60 + local.tm_min;
    uint8_t brightness = display_policy_step(&s_display_policy, cfg, now, presence_valid, presence.occupied,
        light_valid, light.lux, board_7c_has_pwm_backlight(), local_minute);
    if (brightness == 0) lv_obj_remove_flag(s_wake_shield, LV_OBJ_FLAG_HIDDEN);
    else if (s_last_backlight == 0) {
        lv_indev_t *input = lv_indev_get_next(NULL);
        if (!input || lv_indev_get_state(input) == LV_INDEV_STATE_RELEASED)
            lv_obj_add_flag(s_wake_shield, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_last_backlight != brightness && board_7c_set_backlight(brightness) == ESP_OK)
        s_last_backlight = brightness;
    if (cfg->weather_enabled) update_weather_view();
}

static void create_weather_page(lv_obj_t *root)
{
    if(!settings_get()->weather_enabled)return;
    s_weather_page=weather_container(root,0,0,800,480);
    s_weather_heading=weather_text(s_weather_page,"Your weather station",18,91,406,&lv_font_montserrat_22,T->text);
    lv_label_set_long_mode(s_weather_heading,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    const char *tabs[]={"Now","Outlook","Station"};
    for(unsigned i=0;i<3;i++){
        s_weather_sections[i]=weather_container(s_weather_page,0,0,800,480);
        lv_obj_t *button=lv_button_create(s_weather_page);s_weather_tabs[i]=button;
        lv_obj_set_pos(button,448+i*114,84);lv_obj_set_size(button,106,36);
        lv_obj_set_style_radius(button,18,0);lv_obj_set_style_shadow_width(button,0,0);
        lv_obj_t *label=lv_label_create(button);weather_set_text(label,tabs[i]);lv_obj_center(label);
        lv_obj_add_event_cb(button,weather_tab_cb,LV_EVENT_CLICKED,(void *)(uintptr_t)i);
    }
    lv_obj_t *now=s_weather_sections[0];
    lv_obj_t *hero=make_card(now,14,130,310,207);
    lv_obj_set_style_border_color(hero,c(T->accent),0);
    weather_text(hero,"OUTDOOR TEMPERATURE",16,14,270,&lv_font_montserrat_14,T->muted);
    s_weather_summary=weather_text(hero,"--",16,42,194,&font_outfit_semibold_48,T->text);
    s_hero_icon=weather_icon(hero,207,35,86,WX_UNKNOWN);
    weather_text(hero,"Today's outlook",203,124,99,&lv_font_montserrat_14,T->muted);
    s_feels=weather_text(hero,"Feels like --",16,107,190,&lv_font_montserrat_18,T->warm);
    s_humidity=weather_text(hero,"Humidity --",16,153,270,&lv_font_montserrat_16,T->text);
    s_dew=weather_text(hero,"Dew point --",16,177,270,&lv_font_montserrat_16,T->muted);
    lv_obj_t *wind=make_card(now,334,130,216,207);
    weather_text(wind,"WIND",16,14,180,&lv_font_montserrat_14,T->muted);
    s_wind=weather_text(wind,"--",16,47,180,&lv_font_montserrat_22,T->text);
    s_gust=weather_text(wind,"Gust --",16,80,184,&lv_font_montserrat_14,T->muted);
    s_compass=weather_container(wind,114,99,88,88);lv_obj_add_event_cb(s_compass,compass_draw,LV_EVENT_DRAW_MAIN,NULL);
    weather_text(wind,"N",152,96,18,&lv_font_montserrat_14,T->warm);
    s_wind_dir=weather_text(wind,"From --",16,120,95,&lv_font_montserrat_16,T->accent);lv_label_set_long_mode(s_wind_dir,LV_LABEL_LONG_MODE_WRAP);
    lv_obj_t *rain=make_card(now,560,130,226,99);
    weather_text(rain,"RAIN TODAY",16,12,190,&lv_font_montserrat_14,T->muted);
    s_rain_day=weather_text(rain,"--",16,36,192,&lv_font_montserrat_28,T->text);
    s_rain_rate=weather_text(rain,"--",16,73,192,&lv_font_montserrat_14,T->accent);
    lv_obj_t *solar=make_card(now,560,239,226,98);
    weather_text(solar,"SUN & SOLAR",16,12,190,&lv_font_montserrat_14,T->muted);
    s_uv=weather_text(solar,"UV --",16,36,190,&lv_font_montserrat_22,T->warm);
    s_solar=weather_text(solar,"--",16,69,190,&lv_font_montserrat_14,T->muted);
    const char *titles[]={"PRESSURE","HEAT INDEX","SUNRISE / SUNSET","TOMORROW"};
    lv_obj_t **values[]={&s_pressure,&s_risk,&s_sun,&s_tomorrow};
    for(unsigned i=0;i<4;i++){
        lv_obj_t *tile=make_card(now,14+i*195,349,187,98);
        if(i==1){
            s_risk_card=tile;
            lv_obj_set_style_bg_opa(tile,LV_OPA_COVER,0);
            lv_obj_set_style_bg_grad_dir(tile,LV_GRAD_DIR_VER,0);
            s_risk_title=weather_text(tile,titles[i],14,9,159,&lv_font_montserrat_14,0xffffff);
            s_risk=weather_text(tile,"--",14,29,159,&lv_font_montserrat_22,0xffffff);
            s_risk_pill=weather_container(tile,10,63,167,26);
            lv_obj_set_style_radius(s_risk_pill,13,0);
            lv_obj_set_style_bg_opa(s_risk_pill,LV_OPA_COVER,0);
            lv_obj_set_style_border_width(s_risk_pill,1,0);
            s_risk_label=weather_text(s_risk_pill,"UNAVAILABLE",0,0,161,&lv_font_montserrat_14,T->muted);
            lv_obj_set_style_text_align(s_risk_label,LV_TEXT_ALIGN_CENTER,0);lv_obj_center(s_risk_label);
            continue;
        }
        weather_text(tile,titles[i],14,13,159,&lv_font_montserrat_14,T->muted);
        *values[i]=weather_text(tile,"--",14,42,160,i==3?&lv_font_montserrat_16:&lv_font_montserrat_20,i==1?T->warm:T->text);
        if(i>=2){lv_label_set_long_mode(*values[i],LV_LABEL_LONG_MODE_WRAP);lv_obj_set_height(*values[i],50);}
    }
    lv_obj_t *outlook=s_weather_sections[1];
    lv_obj_t *chart_card=make_card(outlook,14,130,772,124);
    s_chart_caption=weather_text(chart_card,"HOURLY OUTLOOK",14,9,742,&lv_font_montserrat_14,T->muted);
    s_hour_chart=weather_container(chart_card,18,37,732,54);lv_obj_add_event_cb(s_hour_chart,chart_draw,LV_EVENT_DRAW_MAIN,NULL);
    for(unsigned i=0;i<4;i++)s_chart_times[i]=weather_text(chart_card,"--",20+i*229,98,62,&lv_font_montserrat_14,T->muted);
    for(unsigned i=0;i<WEATHER_DAYS;i++){
        s_forecast_cards[i]=make_card(outlook,14+i*156,264,148,184);
        lv_obj_add_flag(s_forecast_cards[i],LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_forecast_cards[i],show_day,LV_EVENT_CLICKED,(void *)(uintptr_t)i);
        lv_obj_t *card=s_forecast_cards[i];
        s_day_dates[i]=weather_text(card,"Waiting",14,10,120,&lv_font_montserrat_14,T->text);
        s_day_icons[i]=weather_icon(card,40,27,68,WX_UNKNOWN);
        s_day_highs[i]=weather_text(card,"--",14,95,120,&lv_font_montserrat_22,T->text);
        s_day_lows[i]=weather_text(card,"Low --",14,124,120,&lv_font_montserrat_14,T->muted);
        s_day_rains[i]=weather_text(card,"-- rain",18,147,114,&lv_font_montserrat_14,T->accent);
        lv_obj_t *bar=weather_container(card,18,169,110,4);lv_obj_set_style_bg_color(bar,c(T->card_border),0);lv_obj_set_style_bg_opa(bar,100,0);
        s_day_bars[i]=weather_container(bar,0,0,0,4);lv_obj_set_style_bg_color(s_day_bars[i],c(T->accent),0);lv_obj_set_style_bg_opa(s_day_bars[i],255,0);
    }
    lv_obj_t *detail=make_card(s_weather_sections[2],14,130,772,318);
    lv_obj_add_flag(detail,LV_OBJ_FLAG_SCROLLABLE);lv_obj_set_scroll_dir(detail,LV_DIR_VER);
    for(unsigned i=0;i<WEATHER_MAX_FIELDS;i++){
        lv_obj_t *cell=weather_container(detail,16+(i%3)*249,16+(i/3)*77,232,65);s_weather_fields[i]=cell;
        lv_obj_t *name=weather_text(cell,"",0,0,226,&lv_font_montserrat_14,T->muted);lv_label_set_long_mode(name,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
        lv_obj_t *value=weather_text(cell,"",0,25,226,&lv_font_montserrat_22,T->text);lv_label_set_long_mode(value,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
        lv_obj_add_flag(cell,LV_OBJ_FLAG_HIDDEN);
    }
    s_weather_status=weather_text(s_weather_page,"Waiting for station",18,449,766,&lv_font_montserrat_14,T->muted);
    lv_label_set_long_mode(s_weather_status,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    /* Source attribution persists on every weather view. */
    s_forecast_status=weather_text(s_weather_page,"Forecast waiting",18,464,766,&lv_font_montserrat_14,T->muted);
    lv_label_set_long_mode(s_forecast_status,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    s_page_indicator=weather_text(root,"Controls",82,62,260,&lv_font_montserrat_14,T->muted);
    s_header_hit=weather_container(root,0,0,800,77);lv_obj_add_flag(s_header_hit,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_header_hit,header_navigation_cb,LV_EVENT_GESTURE,NULL);
    lv_obj_add_event_cb(s_header_hit,header_navigation_cb,LV_EVENT_SHORT_CLICKED,NULL);
    weather_section(0);set_page(false);
}
static void create_display_behavior(void)
{
    s_wake_shield = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_wake_shield);
    lv_obj_set_size(s_wake_shield, 800, 480);
    lv_obj_remove_flag(s_wake_shield, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_wake_shield, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_wake_shield, wake_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_wake_shield, wake_cb, LV_EVENT_RELEASED, NULL);
    /* Board init switched the backlight on dimly; ramp up from there. */
    uint8_t target = settings_get()->backlight_percent;
    s_display_policy.brightness = target < BOARD_BOOT_BACKLIGHT_MAX ? target : BOARD_BOOT_BACKLIGHT_MAX;
    lv_timer_create(display_timer_cb, 250, NULL);
}
