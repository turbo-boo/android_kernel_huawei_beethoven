


#ifdef __cplusplus
#if __cplusplus
extern "C" {
#endif
#endif


/*****************************************************************************
  1 ??????????
*****************************************************************************/
#include "frw_timer.h"
#include "frw_main.h"
#include "frw_task.h"

#undef  THIS_FILE_ID
#define THIS_FILE_ID OAM_FILE_ID_FRW_TIMER_C

/*****************************************************************************
  2 ????????????
*****************************************************************************/
oal_dlist_head_stru         g_ast_timer_list[WLAN_FRW_MAX_NUM_CORES];
oal_spin_lock_stru          g_ast_timer_list_spinlock[WLAN_FRW_MAX_NUM_CORES];
oal_timer_list_stru         g_st_timer;
oal_spin_lock_stru          g_st_sys_timer_spinlock;    //????timer????????????????????
oal_uint32                  g_ul_stop_timestamp = 0;
oal_uint32                  g_ul_restart_timestamp = 0;
oal_uint32                  g_ul_max_deep_sleep_time = 0;        //????????????????????
oal_uint32                  g_ul_need_restart = OAL_FALSE;
oal_uint32                  g_ul_frw_open = OAL_FALSE;  //????timer????????????????
oal_uint32                  g_ul_frw_timer_running = 0; //timer????????
oal_uint32                  g_ul_frw_kicked = OAL_FALSE; /* a timer was armed while the sys timer was not pending */

/* longest sleep of the sys timer when no frw timer is armed */
#define FRW_TIMER_IDLE_TIME     1000


#ifdef _PRE_DEBUG_MODE

oal_uint32                  g_ul_os_time = 0;
frw_timeout_track_stru      g_st_timeout_track[FRW_TIMEOUT_TRACK_NUM];
oal_uint8                   g_uc_timeout_track_idx = 0;
#endif
/*****************************************************************************
  3 ????????
*****************************************************************************/
OAL_STATIC OAL_INLINE oal_void __frw_timer_immediate_destroy_timer(oal_uint32 ul_file_id,
                                                                               oal_uint32 ul_line_num,
                                                                               frw_timeout_stru *pst_timeout);



oal_void  frw_timer_sys_start(void)
{

    OAL_IO_PRINT("frw_timer_sys_start\r\n");

    oal_spin_lock_bh(&g_st_sys_timer_spinlock);

    if(OAL_FALSE==g_ul_frw_open)
    {
    #ifdef _PRE_FRW_TIMER_BIND_CPU
        oal_timer_start_on(&g_st_timer, FRW_TIMER_DEFAULT_TIME, 0);
    #else
        oal_timer_start(&g_st_timer, FRW_TIMER_DEFAULT_TIME);
    #endif
        g_ul_frw_open = OAL_TRUE;
    }

    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);

}



oal_void  frw_timer_sys_stop(void)
{
    OAL_IO_PRINT("frw_timer_sys_stop\r\n");

    oal_spin_lock_bh(&g_st_sys_timer_spinlock);
    if(OAL_TRUE==g_ul_frw_open)
    {
        g_ul_frw_open = OAL_FALSE;

        oal_spin_unlock_bh(&g_st_sys_timer_spinlock);

        oal_timer_delete_sync(&g_st_timer);

        return;
    }

    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);

}



oal_void  frw_timer_sys_restart(oal_uint32 ul_delay)
{
    oal_spin_lock_bh(&g_st_sys_timer_spinlock);

    /*Only restart when TRUE*/
    if(OAL_TRUE==g_ul_frw_open)
    {
        if (OAL_TRUE == g_ul_frw_kicked)
        {
            ul_delay = FRW_TIMER_DEFAULT_TIME;
            g_ul_frw_kicked = OAL_FALSE;
        }
        #ifdef _PRE_FRW_TIMER_BIND_CPU
            oal_timer_start_on(&g_st_timer, ul_delay, 0);
        #else
            oal_timer_start(&g_st_timer, ul_delay);
        #endif
    }

    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);

}

/* 32-bit wrapped millisecond subtraction; OAL_TIME_GET_RUNTIME() is not wrap-safe. */
OAL_STATIC OAL_INLINE oal_uint32  frw_timer_elapsed_ms(oal_uint32 ul_start, oal_uint32 ul_end)
{
    return ul_end - ul_start;
}

/* Bring the sys timer forward when a frw timer now expires before it fires. */
OAL_STATIC oal_void  frw_timer_sys_kick(oal_uint32 ul_timeout)
{
    oal_ulong ul_expires = jiffies + msecs_to_jiffies(OAL_MAX(ul_timeout, FRW_TIMER_DEFAULT_TIME));

    oal_spin_lock_bh(&g_st_sys_timer_spinlock);
    if (OAL_TRUE == g_ul_frw_open)
    {
#ifdef _PRE_FRW_TIMER_BIND_CPU
        /*
         * Take ownership before re-arming: the callback re-arms under this
         * lock, so add_timer_on() never sees a timer that is still queued.
         */
        if (oal_timer_delete(&g_st_timer))
        {
            if (time_before(g_st_timer.expires, ul_expires))
                ul_expires = g_st_timer.expires;
            g_st_timer.expires = ul_expires;
            add_timer_on(&g_st_timer, 0);
        }
        else
        {
            /* running timer: let its callback rescan for the new timer */
            g_ul_frw_kicked = OAL_TRUE;
        }
#else
        if (!timer_pending(&g_st_timer))
        {
            g_ul_frw_kicked = OAL_TRUE;
        }
        else if (time_after(g_st_timer.expires, ul_expires))
        {
            mod_timer(&g_st_timer, ul_expires);
        }
#endif
    }
    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);
}




oal_void  frw_timer_init(oal_uint32 ul_delay, oal_timer_func p_func, oal_uint ui_arg)
{
    oal_uint32 ul_core_id;

    for(ul_core_id = 0; ul_core_id < WLAN_FRW_MAX_NUM_CORES; ul_core_id++)
    {
        oal_dlist_init_head(&g_ast_timer_list[ul_core_id]);
        oal_spin_lock_init(&g_ast_timer_list_spinlock[ul_core_id]);
    }
    oal_timer_init(&g_st_timer, ul_delay, p_func, ui_arg);
    oal_spin_lock_init(&g_st_sys_timer_spinlock);

    //frw_timer_sys_start();

#ifdef _PRE_DEBUG_MODE
    OAL_MEMZERO(g_st_timeout_track, OAL_SIZEOF(frw_timeout_track_stru) * FRW_TIMEOUT_TRACK_NUM);
#endif
}


oal_void  frw_timer_exit(oal_void)
{
    oal_timer_delete_sync(&g_st_timer);
}


oal_void  frw_timer_restart(oal_void)
{
    oal_spin_lock_bh(&g_st_sys_timer_spinlock);

    /* ??????????*/
    if(OAL_FALSE == g_ul_need_restart)
    {
        oal_spin_unlock_bh(&g_st_sys_timer_spinlock);
        return;
    }

    oal_timer_start(&g_st_timer, FRW_TIMER_DEFAULT_TIME);

    g_ul_need_restart = OAL_FALSE;

    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);
}



oal_void  frw_timer_stop(oal_void)
{
    /* stop frw sys timer,record the stop time for restart timer to recalculate timestamp*/
    oal_spin_lock_bh(&g_st_sys_timer_spinlock);

    g_ul_stop_timestamp = (oal_uint32)OAL_TIME_GET_STAMP_MS();

    oal_timer_delete(&g_st_timer);

    g_ul_need_restart = OAL_TRUE;

    oal_spin_unlock_bh(&g_st_sys_timer_spinlock);
}


OAL_STATIC oal_void  frw_timer_dump(oal_uint32 ul_core_id)
{
    oal_dlist_head_stru   *pst_timeout_entry;
    frw_timeout_stru      *pst_timeout_element;

    pst_timeout_entry = g_ast_timer_list[ul_core_id].pst_next;
    while (pst_timeout_entry != &g_ast_timer_list[ul_core_id])
    {
        if(OAL_PTR_NULL == pst_timeout_entry)
        {
            OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_dump:: time broken break}");
            break;
        }

        if(NULL == pst_timeout_entry->pst_next)
        {
            /*If next is null,
             the pst_timeout_entry stru maybe released or memset*/
            OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_dump:: pst_next is null,dump mem}");
            oal_print_hex_dump(((oal_uint8 *)pst_timeout_entry) - 64, 128, 32, "timer broken: ");
        }

        pst_timeout_element = OAL_DLIST_GET_ENTRY(pst_timeout_entry, frw_timeout_stru, st_entry);
        pst_timeout_entry = pst_timeout_entry->pst_next;
        OAM_ERROR_LOG4(0, OAM_SF_FRW, "{frw_timer_dump:: time_stamp[0x%x] timeout[%d] deleting[%d] enabled[%d]}"
                                      , pst_timeout_element->ul_time_stamp
                                      , pst_timeout_element->ul_timeout
                                      , pst_timeout_element->en_is_deleting
                                      , pst_timeout_element->en_is_enabled);
        OAM_ERROR_LOG3(0, OAM_SF_FRW, "{frw_timer_dump:: module_id[%d] file_id[%d] line_num[%d]}"
                                      , pst_timeout_element->en_module_id
                                      , pst_timeout_element->ul_file_id
                                      , pst_timeout_element->ul_line_num);
#if (_PRE_MULTI_CORE_MODE_OFFLOAD_DMAC == _PRE_MULTI_CORE_MODE)
#ifdef CONFIG_PRINTK
        if(pst_timeout_element->p_func)
            printk(KERN_ERR"frw_timer_dump func : %pF\n",pst_timeout_element->p_func);
#endif
#endif
    }
}


#if 0

OAL_STATIC oal_uint32  frw_timer_check_list(oal_void)
{
    oal_dlist_head_stru   *pst_timeout_entry;

    pst_timeout_entry = g_st_timer_list.pst_next;
    while (pst_timeout_entry != &g_st_timer_list)
    {
       if (OAL_PTR_NULL == pst_timeout_entry)
        {
            OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_check_list:: the timer list is broken! }");
            return OAL_FAIL;
        }

        pst_timeout_entry = pst_timeout_entry->pst_next;
    }

    return OAL_SUCC;
}
#endif

oal_uint32  frw_timer_timeout_proc(frw_event_mem_stru *pst_timeout_event)
{
    oal_dlist_head_stru *pst_timeout_entry;
    frw_timeout_stru    *pst_timeout_element;
    oal_uint32           ul_present_time;
    oal_uint32           ul_end_time;
    oal_uint32           ul_runtime;
    oal_uint32           ul_core_id;
    oal_uint32           ul_runtime_func_start  = 0;
    oal_uint32           ul_runtime_func_end  = 0;
    oal_uint32           ul_endtime_func  = 0;

#ifdef _PRE_DEBUG_MODE
    oal_uint32           ul_sum_time    = 0;
    oal_uint32           ul_start_time  = 0;

    if (OAL_TRUE == g_en_event_track_switch)
    {
        OAL_MEMZERO(&g_st_timeout_track[g_uc_timeout_track_idx], OAL_SIZEOF(frw_timeout_track_stru));
    }
#endif

    if (OAL_UNLIKELY(OAL_PTR_NULL == pst_timeout_event))
    {
        OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_timeout_proc:: pst_timeout_event is null ptr!}");
        return OAL_ERR_CODE_PTR_NULL;
    }

    ul_present_time = (oal_uint32)OAL_TIME_GET_STAMP_MS();

    ul_core_id = OAL_GET_CORE_ID();

    /* ?????????????? */
    oal_spin_lock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
    pst_timeout_entry = g_ast_timer_list[ul_core_id].pst_next;

    while (pst_timeout_entry != &g_ast_timer_list[ul_core_id])
    {

        if (OAL_PTR_NULL == pst_timeout_entry)
        {
            OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_timeout_proc:: the timer list is broken! }");
            frw_timer_dump(ul_core_id);
            OAL_BUG_ON(1);
            break;
        }

        pst_timeout_element = OAL_DLIST_GET_ENTRY(pst_timeout_entry, frw_timeout_stru, st_entry);

        /* ?????????????????????????????????????????????? */
        if ((OAL_TRUE == pst_timeout_element->en_is_deleting)
         || (OAL_FALSE == pst_timeout_element->en_is_enabled))
        {
            pst_timeout_entry = pst_timeout_entry->pst_next;
            continue;
        }

        pst_timeout_element->ul_curr_time_stamp = ul_present_time;
        ul_runtime = frw_timer_elapsed_ms(pst_timeout_element->ul_time_stamp, ul_present_time);

        /* ??????????????????????????????????????????????????pst_timeout_element->ul_time_stamp????????ul_present_time
           ????ul_runtime????????????ul_runtime?????????????? */
        if (ul_runtime >= pst_timeout_element->ul_timeout && ul_runtime < FRW_TIMER_MAX_TIMEOUT)
        {
            if (OAL_TRUE != pst_timeout_element->en_is_periodic)
            {
                //__frw_timer_immediate_destroy_timer(THIS_FILE_ID, __LINE__, pst_timeout_element);
                pst_timeout_element->en_is_deleting = OAL_TRUE;
            }
            else
            {
                pst_timeout_element->ul_time_stamp = (oal_uint32)OAL_TIME_GET_STAMP_MS();
            }

#ifdef _PRE_DEBUG_MODE
            ul_start_time = oal_5115timer_get_10ns();
#endif
            ul_runtime_func_start = (oal_uint32)OAL_TIME_GET_STAMP_MS();
            pst_timeout_element->en_is_running = OAL_TRUE;

            oal_spin_unlock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
            pst_timeout_element->p_func(pst_timeout_element->p_timeout_arg);
            oal_spin_lock_bh(&g_ast_timer_list_spinlock[ul_core_id]);

            pst_timeout_element->en_is_running = OAL_FALSE;

            ul_endtime_func = (oal_uint32)OAL_TIME_GET_STAMP_MS();
            ul_runtime_func_end = frw_timer_elapsed_ms(ul_runtime_func_start, ul_endtime_func);
            if((oal_uint32)OAL_JIFFIES_TO_MSECS(2) <= ul_runtime_func_end)
            {
                OAM_WARNING_LOG4(0, OAM_SF_FRW, "{frw_timer_timeout_proc:: fileid=%u, linenum=%u, moduleid=%u, runtime=%u}",
                pst_timeout_element->ul_file_id,
                pst_timeout_element->ul_line_num,
                pst_timeout_element->en_module_id,
                ul_runtime_func_end);
            }

#ifdef _PRE_DEBUG_MODE

            if (OAL_TRUE == g_en_event_track_switch)
            {
                g_st_timeout_track[g_uc_timeout_track_idx].st_timer_track[g_st_timeout_track[g_uc_timeout_track_idx].uc_timer_cnt].ul_file_id = pst_timeout_element->ul_file_id;
                g_st_timeout_track[g_uc_timeout_track_idx].st_timer_track[g_st_timeout_track[g_uc_timeout_track_idx].uc_timer_cnt].ul_line_num = pst_timeout_element->ul_line_num;
                g_st_timeout_track[g_uc_timeout_track_idx].st_timer_track[g_st_timeout_track[g_uc_timeout_track_idx].uc_timer_cnt].ul_execute_time = ul_start_time - oal_5115timer_get_10ns();
                ul_sum_time += g_st_timeout_track[g_uc_timeout_track_idx].st_timer_track[g_st_timeout_track[g_uc_timeout_track_idx].uc_timer_cnt].ul_execute_time;
            }
#endif
        }
        else if(ul_runtime >= FRW_TIMER_MAX_TIMEOUT)
        {
            OAM_ERROR_LOG4(0, OAM_SF_FRW, "{timer running time abnormal: fileid=%u, linenum=%u, timestamp=%u, present timestamp=%u}",
                                                pst_timeout_element->ul_file_id,
                                                pst_timeout_element->ul_line_num,
                                                pst_timeout_element->ul_time_stamp,
                                                ul_present_time);

        }

#ifdef _PRE_DEBUG_MODE

        if (OAL_TRUE == g_en_event_track_switch)
        {
            OAL_INCR(g_st_timeout_track[g_uc_timeout_track_idx].uc_timer_cnt, FRW_TIMER_TRACK_NUM);
        }
#endif

        pst_timeout_entry = pst_timeout_entry->pst_next;

    }
    oal_spin_unlock_bh(&g_ast_timer_list_spinlock[ul_core_id]);

#ifdef _PRE_DEBUG_MODE
    if (OAL_TRUE == g_en_event_track_switch)
    {
        if ((ul_sum_time * 10) > 300000)
        {
            OAL_INCR(g_uc_timeout_track_idx, FRW_TIMEOUT_TRACK_NUM);
        }
    }
#endif

    /* ???????????????????? */
    oal_spin_lock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
    pst_timeout_entry = g_ast_timer_list[ul_core_id].pst_next;

    while (pst_timeout_entry != &g_ast_timer_list[ul_core_id])
    {

        if (OAL_PTR_NULL == pst_timeout_entry)
        {
            OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_timeout_proc:: delete the timer list is broken! }");
            frw_timer_dump(ul_core_id);
            break;
        }

        pst_timeout_element = OAL_DLIST_GET_ENTRY(pst_timeout_entry, frw_timeout_stru, st_entry);

        pst_timeout_entry = pst_timeout_entry->pst_next;

        if (OAL_FALSE == pst_timeout_element->en_is_deleting)
        {
            continue;
        }

        __frw_timer_immediate_destroy_timer(pst_timeout_element->ul_file_id, pst_timeout_element->ul_line_num, pst_timeout_element);


    }
    oal_spin_unlock_bh(&g_ast_timer_list_spinlock[ul_core_id]);

    ul_end_time = (oal_uint32)OAL_TIME_GET_STAMP_MS();
    ul_runtime = frw_timer_elapsed_ms(ul_present_time, ul_end_time);
    /* ??device?????????????????? */
    if (ul_runtime > (oal_uint32)OAL_JIFFIES_TO_MSECS(2))
    {
        OAM_WARNING_LOG1(0, OAM_SF_FRW, "{frw_timer_timeout_proc:: timeout process exucte time too long time[%d]}", ul_runtime);
    }

    return OAL_SUCC;
}




oal_void  frw_timer_add_timer(frw_timeout_stru *pst_timeout)
{
    if (OAL_PTR_NULL == pst_timeout)
    {
        OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_add_timer:: OAL_PTR_NULL == pst_timeout}");
        return;
    }

    oal_dlist_add_tail(&pst_timeout->st_entry, &g_ast_timer_list[pst_timeout->ul_core_id]);
}


oal_void  frw_timer_create_timer(
							oal_uint32 ul_file_id,
                            oal_uint32 ul_line_num,
                            frw_timeout_stru *pst_timeout,
                            frw_timeout_func  p_timeout_func,
                            oal_uint32 ul_timeout,
                            oal_void *p_timeout_arg,
                            oal_bool_enum_uint8  en_is_periodic,
                            oam_module_id_enum_uint16   en_module_id,
                            oal_uint32 ul_core_id)
{
    if (OAL_PTR_NULL == pst_timeout)
    {
        OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_create_timer:: OAL_PTR_NULL == pst_timeout}");
        return;
    }

#if (_PRE_MULTI_CORE_MODE_OFFLOAD_DMAC == _PRE_MULTI_CORE_MODE)
    pst_timeout->ul_core_id     = 0;
#else
    pst_timeout->ul_core_id     = ul_core_id;
#endif

    oal_spin_lock_bh(&g_ast_timer_list_spinlock[pst_timeout->ul_core_id]);

    pst_timeout->p_func         = p_timeout_func;
    pst_timeout->p_timeout_arg  = p_timeout_arg;
    pst_timeout->ul_timeout     = ul_timeout;
    pst_timeout->ul_time_stamp  = (oal_uint32)OAL_TIME_GET_STAMP_MS();
    pst_timeout->en_is_periodic = en_is_periodic;
    pst_timeout->en_module_id   = en_module_id;
    pst_timeout->ul_file_id     = ul_file_id;
    pst_timeout->ul_line_num    = ul_line_num;
    pst_timeout->en_is_enabled  = OAL_TRUE;       /* ???????? */
    pst_timeout->en_is_deleting = OAL_FALSE;


    if (OAL_TRUE != pst_timeout->en_is_registerd)
    {
        pst_timeout->en_is_running  = OAL_FALSE;
        pst_timeout->en_is_registerd= OAL_TRUE;       /* ???????? */
        frw_timer_add_timer(pst_timeout);
    }

    oal_spin_unlock_bh(&g_ast_timer_list_spinlock[pst_timeout->ul_core_id]);
    frw_timer_sys_kick(ul_timeout);

    return;
}


oal_void  frw_timer_destroy_timer(oal_uint32 ul_file_id,
                                       oal_uint32 ul_line_num,
                                       frw_timeout_stru *pst_timeout)
{
    if (OAL_PTR_NULL == pst_timeout->st_entry.pst_prev || OAL_PTR_NULL == pst_timeout->st_entry.pst_next)
    {
        return;
    }

    if (OAL_FALSE == pst_timeout->en_is_registerd)
    {
        OAM_WARNING_LOG0(0, OAM_SF_FRW, "{frw_timer_destroy_timer::This timer is not enabled it should not be deleted}");

        return;
    }

    pst_timeout->en_is_enabled   = OAL_FALSE;
    pst_timeout->en_is_deleting  = OAL_TRUE;

    // oam_report_timer_track(ul_file_id, ul_line_num, OAM_TIMER_TRACK_TYPE_DESTROY);
}


OAL_STATIC OAL_INLINE oal_void __frw_timer_immediate_destroy_timer(oal_uint32 ul_file_id,
                                                    oal_uint32 ul_line_num,
                                                    frw_timeout_stru *pst_timeout)
{
    if (OAL_PTR_NULL == pst_timeout->st_entry.pst_prev || OAL_PTR_NULL == pst_timeout->st_entry.pst_next)
    {
        return;
    }

    if (OAL_FALSE == pst_timeout->en_is_registerd)
    {
        OAM_WARNING_LOG0(0, OAM_SF_FRW, "{frw_timer_immediate_destroy_timer::This timer is not enabled it should not be deleted}");

        return;
    }

    if(OAL_TRUE == pst_timeout->en_is_running)
    {
        OAM_WARNING_LOG2(0, OAM_SF_FRW, "{This timer is running when deleting,delay to delete it. file id[%d],line[%d]}",ul_file_id,ul_line_num);
        frw_timer_destroy_timer(ul_file_id,ul_line_num,pst_timeout);
        return;
    }

    pst_timeout->en_is_enabled   = OAL_FALSE;
    pst_timeout->en_is_registerd = OAL_FALSE;
    pst_timeout->en_is_deleting  = OAL_FALSE;

    oal_dlist_delete_entry(&pst_timeout->st_entry);
}



oal_void  frw_timer_immediate_destroy_timer(oal_uint32 ul_file_id,
                                                    oal_uint32 ul_line_num,
                                                    frw_timeout_stru *pst_timeout)
{
    oal_spin_lock_bh(&g_ast_timer_list_spinlock[pst_timeout->ul_core_id]);
    __frw_timer_immediate_destroy_timer(ul_file_id, ul_line_num, pst_timeout);
    oal_spin_unlock_bh(&g_ast_timer_list_spinlock[pst_timeout->ul_core_id]);
}


oal_void  frw_timer_restart_timer(frw_timeout_stru *pst_timeout, oal_uint32 ul_timeout, oal_bool_enum_uint8  en_is_periodic)
{
    if (OAL_PTR_NULL == pst_timeout)
    {
        OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_restart_timer:: OAL_PTR_NULL == pst_timeout}");
        return;
    }


    pst_timeout->ul_time_stamp      = (oal_uint32)OAL_TIME_GET_STAMP_MS();
    pst_timeout->ul_timeout         = ul_timeout;
    pst_timeout->en_is_periodic     = en_is_periodic;
    pst_timeout->en_is_enabled      = OAL_TRUE;
    pst_timeout->en_is_deleting     = OAL_FALSE;
    frw_timer_sys_kick(ul_timeout);
}



oal_void  frw_timer_stop_timer(frw_timeout_stru *pst_timeout)
{
    if (OAL_PTR_NULL == pst_timeout)
    {
        OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_stop_timer:: OAL_PTR_NULL == pst_timeout}");
        return;
    }

    pst_timeout->en_is_enabled = OAL_FALSE;
}

/* ms until the earliest armed timer expires, 0 if one is already due */
OAL_STATIC oal_uint32  frw_timer_next_delay(oal_void)
{
    oal_dlist_head_stru *pst_entry;
    frw_timeout_stru    *pst_timer;
    oal_uint32           ul_now = (oal_uint32)OAL_TIME_GET_STAMP_MS();
    oal_uint32           ul_delay = FRW_TIMER_IDLE_TIME;
    oal_uint32           ul_runtime;
    oal_uint32           ul_core_id;

    for (ul_core_id = 0; ul_core_id < WLAN_FRW_MAX_NUM_CORES; ul_core_id++)
    {
        oal_spin_lock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
        for (pst_entry = g_ast_timer_list[ul_core_id].pst_next;
             (OAL_PTR_NULL != pst_entry) && (pst_entry != &g_ast_timer_list[ul_core_id]);
             pst_entry = pst_entry->pst_next)
        {
            pst_timer = OAL_DLIST_GET_ENTRY(pst_entry, frw_timeout_stru, st_entry);
            /* pending deletions are unlinked by the next timeout proc; keep that prompt */
            if (OAL_TRUE == pst_timer->en_is_deleting)
            {
                ul_delay = 0;
                break;
            }
            if (OAL_FALSE == pst_timer->en_is_enabled)
            {
                continue;
            }
            ul_runtime = frw_timer_elapsed_ms(pst_timer->ul_time_stamp, ul_now);
            if (ul_runtime >= FRW_TIMER_MAX_TIMEOUT)
            {
                continue;
            }
            if (ul_runtime >= pst_timer->ul_timeout)
            {
                ul_delay = 0;
                break;
            }
            ul_delay = OAL_MIN(ul_delay, pst_timer->ul_timeout - ul_runtime);
        }
        oal_spin_unlock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
    }

    return ul_delay;
}


oal_uint8 g_uc_timer_pause = OAL_FALSE;
#if defined(_PRE_FRW_TIMER_BIND_CPU) && defined(CONFIG_NR_CPUS)
oal_uint32 g_ul_frw_timer_cpu_count[CONFIG_NR_CPUS] = {0};
#endif

oal_void  frw_timer_timeout_proc_event(oal_uint ui_arg)
{
    frw_event_mem_stru *pst_event_mem;
    frw_event_stru     *pst_event;
    oal_uint32          ul_core_id = 0;
    oal_uint8           uc_vap_id = 0;
    oal_uint32          ul_delay;

#ifdef _PRE_DEBUG_MODE
    oal_uint32          ul_time = 0;

    if (OAL_TRUE == g_en_event_track_switch)
    {
        if (0 == g_ul_os_time)
        {
            g_ul_os_time = oal_5115timer_get_10ns();
        }
        else
        {
            ul_time = oal_5115timer_get_10ns();
            g_st_timeout_track[g_uc_timeout_track_idx].ul_os_timer_interval = g_ul_os_time - ul_time;
            g_ul_os_time = ul_time;
        }
    }
#endif

    g_ul_frw_timer_running++;

    /*??2048*10ms,??20s????????*/
    if(0==(g_ul_frw_timer_running&0x7FF))
    {
        OAL_IO_PRINT("frw_timer_timeout_proc_event %d\r\n",g_ul_frw_timer_running);
    }


#if defined(_PRE_FRW_TIMER_BIND_CPU) && defined(CONFIG_NR_CPUS)
    do{
        oal_uint32 cpu_id = smp_processor_id();
        if(cpu_id < CONFIG_NR_CPUS)
        {
            g_ul_frw_timer_cpu_count[cpu_id]++;
        }
    }while(0);
#endif

    if(OAL_TRUE == g_uc_timer_pause)
    {
       return;
    }

    /* nothing due yet: sleep until the earliest timer instead of polling */
    ul_delay = frw_timer_next_delay();
    if (0 != ul_delay)
    {
        frw_timer_sys_restart(ul_delay);
        return;
    }

/*lint -e539*//*lint -e830*/
#ifdef _PRE_WLAN_FEATURE_SMP_SUPPORT
    for(ul_core_id = 0; ul_core_id < WLAN_FRW_MAX_NUM_CORES; ul_core_id++)
    {
        if(frw_task_get_state(ul_core_id))
        {
#endif
            /* ??????????????????????????????????????????????????????2 */
            if(OAL_FALSE == frw_is_vap_event_queue_empty(ul_core_id, uc_vap_id, FRW_EVENT_TYPE_TIMEOUT))
            {
                /* ?????????? */
                frw_timer_sys_restart(FRW_TIMER_DEFAULT_TIME);
                return ;
            }

            pst_event_mem = FRW_EVENT_ALLOC(OAL_SIZEOF(frw_event_stru));
            /* ?????????? */
            if (OAL_UNLIKELY(OAL_PTR_NULL == pst_event_mem))
            {
                /* ?????????? */
                frw_timer_sys_restart(FRW_TIMER_DEFAULT_TIME);
                OAM_ERROR_LOG0(0, OAM_SF_FRW, "{frw_timer_timeout_proc_event:: FRW_EVENT_ALLOC failed!}");
                return;
            }

            pst_event = (frw_event_stru *)pst_event_mem->puc_data;

            /* ?????????? */
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), en_type, (FRW_EVENT_TYPE_TIMEOUT));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), uc_sub_type, (FRW_TIMEOUT_TIMER_EVENT));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), us_length, (WLAN_MEM_EVENT_SIZE1));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), en_pipeline, (FRW_EVENT_PIPELINE_STAGE_0));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), uc_chip_id, (0));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), uc_device_id, (0));
            FRW_FIELD_SETUP((&pst_event->st_event_hdr), uc_vap_id, (0));

            /* ?????? */
#ifdef _PRE_WLAN_FEATURE_SMP_SUPPORT
            frw_event_post_event(pst_event_mem, ul_core_id);
#else
            frw_event_dispatch_event(pst_event_mem);
#endif
            FRW_EVENT_FREE(pst_event_mem);
#ifdef _PRE_WLAN_FEATURE_SMP_SUPPORT
        }
    }
#endif
/*lint +e539*//*lint +e830*/
    /* ?????????? */
    frw_timer_sys_restart(FRW_TIMER_DEFAULT_TIME);

}




oal_void  frw_timer_delete_all_timer(oal_void)
{

    oal_dlist_head_stru *pst_timeout_entry;
    frw_timeout_stru    *pst_timeout_element;

    oal_uint32           ul_core_id;

    for(ul_core_id = 0; ul_core_id < WLAN_FRW_MAX_NUM_CORES; ul_core_id++)
    {
        oal_spin_lock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
        /* ???????????????????? */
        pst_timeout_entry = g_ast_timer_list[ul_core_id].pst_next;

        while (pst_timeout_entry != &g_ast_timer_list[ul_core_id])
        {
            pst_timeout_element = OAL_DLIST_GET_ENTRY(pst_timeout_entry, frw_timeout_stru, st_entry);

            pst_timeout_entry = pst_timeout_entry->pst_next;

            /* ?????????? */
            oal_dlist_delete_entry(&pst_timeout_element->st_entry);
#if 0
	        if (oal_dlist_is_empty(&g_st_timer_list))
	        {
	            oal_timer_delete_sync(&g_st_timer);
	        }
#endif
        }
        oal_spin_unlock_bh(&g_ast_timer_list_spinlock[ul_core_id]);
    }

}


oal_void  frw_timer_dump_timer(oal_uint32 ul_core_id)
{
    oal_dlist_head_stru *pst_dlist_entry;
    frw_timeout_stru    *pst_timer;
    oal_uint32           ul_cnt = 0;

    OAM_WARNING_LOG1(0, OAM_SF_ANY, "frw_timer_dump_timer::timer dump start. timestamp=%d",(oal_uint32)OAL_TIME_GET_STAMP_MS());
    OAL_DLIST_SEARCH_FOR_EACH(pst_dlist_entry, &g_ast_timer_list[ul_core_id])
    {
        pst_timer = OAL_DLIST_GET_ENTRY(pst_dlist_entry, frw_timeout_stru, st_entry);

        OAM_WARNING_LOG4(0, OAM_SF_ANY, "TIMER NO.%d, file id[%d], line num[%d], func addr[0x%08x]",
                        ul_cnt, pst_timer->ul_file_id, pst_timer->ul_line_num, pst_timer->p_func);
        OAM_WARNING_LOG4(0, OAM_SF_ANY, "tiemr enabled[%d], running[%d], registerd[%d], deleting[%d]",
                        pst_timer->en_is_enabled, pst_timer->en_is_running, pst_timer->en_is_registerd, pst_timer->en_is_deleting);
        OAM_WARNING_LOG4(0, OAM_SF_ANY, "timerout[%u], start timer stamp[%u], curr timer stamp[%u], period[%d]",
                        pst_timer->ul_timeout, pst_timer->ul_time_stamp, pst_timer->ul_curr_time_stamp, pst_timer->en_is_periodic);
        ul_cnt++;
    }
    OAM_WARNING_LOG0(0, OAM_SF_ANY, "frw_timer_dump_timer::timer dump end.");

}

/*lint -e578*//*lint -e19*/
oal_module_symbol(frw_timer_restart_timer);
oal_module_symbol(frw_timer_destroy_timer);
oal_module_symbol(frw_timer_create_timer);
oal_module_symbol(frw_timer_dump_timer);
oal_module_symbol(frw_timer_stop_timer);
oal_module_symbol(frw_timer_add_timer);
oal_module_symbol(frw_timer_immediate_destroy_timer);
oal_module_symbol(frw_timer_delete_all_timer);
oal_module_symbol(g_uc_timer_pause);

#ifdef _PRE_DEBUG_MODE
oal_module_symbol(g_st_timeout_track);
oal_module_symbol(g_uc_timeout_track_idx);
#endif

oal_module_symbol(frw_timer_restart);
oal_module_symbol(frw_timer_stop);
oal_module_symbol(frw_timer_sys_start);
oal_module_symbol(g_ul_frw_open);







#ifdef __cplusplus
    #if __cplusplus
        }
    #endif
#endif

